#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtTest>

#include <optional>

#include "TestPlatform.h"
#include "core/Builders.h"
#include "core/Prereqs.h"
#include "core/Resolved.h"
#include "core/Resolver.h"

// The host encoder's own --codec gate, compiled here as it is there (it carries no ffmpeg).
#include "../vendor/native/remora-encoder-names.h"

using namespace remora;

// every target's connect needs the local adb client (the mirror client is the remora binary
// itself since the cutover, bd remora-28ix.2 — no external tool to require)
static HostCapabilities withTools() {
    HostCapabilities c;
    c.adbPresent = true;
    return c;
}

// Bare readiness asks about this machine's docker, which only a Linux client has. The client's OS
// is an input (HostCapabilities::localOs), so these rows hold on a Windows build as well; what
// Windows answers instead is windowsBareIsOneLinuxRefusal.
static HostCapabilities linuxClient() {
    HostCapabilities c = withTools();
    c.localOs = LocalOs::Unix;
    return c;
}

static QByteArray readAll(const QString &path) {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("unreadable");
}

// a file's bytes, or none at all when it is missing or unreadable (never a stand-in text)
static QByteArray readSource(const QString &path) {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

// Every way the host encoder's source could reach a QSV encoder that its --codec gate would not
// see: a QSV hardware device, a QSV name or device string, and QSV in resolve_codec's automatic
// choice. A source with nothing in it, or without the gate and the choice to inspect, is a fault
// too, so that absence never reads as clean.
static QStringList qsvSourceFaults(const QByteArray &bytes) {
    const QString src = QString::fromUtf8(bytes);
    if (src.trimmed().isEmpty()) return {QStringLiteral("the source is missing, unreadable or empty")};
    QStringList faults;
    // it is the encoder whose gate the header's list is
    if (!src.contains(QLatin1String("#include \"remora-encoder-names.h\"")) ||
        !src.contains(QLatin1String("remora_encoder_name_allowed(codec_name)")))
        faults << QStringLiteral("it does not gate --codec through remora-encoder-names.h");

    const QRegularExpressionMatch device =
        QRegularExpression(QStringLiteral("\\bAV_HWDEVICE_TYPE_QSV\\b"),
                           QRegularExpression::CaseInsensitiveOption)
            .match(src);
    if (device.hasMatch()) faults << QStringLiteral("it names a QSV device: ") + device.captured(0);
    // C string literals, escapes kept whole so an escaped quote does not end one early
    const QRegularExpression literal(QStringLiteral("\"((?:[^\"\\\\\n]|\\\\.)*)\""));
    for (auto it = literal.globalMatch(src); it.hasNext();) {
        const QString s = it.next().captured(1);
        if (s.contains(QLatin1String("qsv"), Qt::CaseInsensitive))
            faults << QStringLiteral("it hard-codes a QSV name: \"%1\"").arg(s);
    }

    // the automatic choice, alone: from its definition to the function's closing brace
    const qsizetype from = src.indexOf(QLatin1String("\nresolve_codec(const char *"));
    const qsizetype to = from < 0 ? -1 : src.indexOf(QLatin1String("\n}\n"), from);
    if (to < 0) return faults << QStringLiteral("resolve_codec's definition was not found");
    const QString resolve = src.mid(from, to - from);
    if (!literal.match(resolve).hasMatch())
        faults << QStringLiteral("resolve_codec names no encoder at all");
    if (resolve.contains(QLatin1String("qsv"), Qt::CaseInsensitive))
        faults << QStringLiteral("resolve_codec can choose QSV");
    return faults;
}

// The hardware device types the host decoder's source can create, read from the source itself:
// the type named in each av_hwdevice_ctx_create* call, in source order. Anything that would let a
// device type escape that reading is a fault — a call whose type is not a literal
// AV_HWDEVICE_TYPE_ constant, a type looked up or iterated at run time, VDPAU named anywhere in
// the code — and so is a source with no device creation at all, so that absence never reads as
// clean. Comments are dropped first: they create nothing.
struct DeviceCandidates {
    QStringList types;
    QStringList faults;
};

static DeviceCandidates decoderDeviceCandidates(const QByteArray &bytes) {
    QString src = QString::fromUtf8(bytes);
    if (src.trimmed().isEmpty()) return {{}, {QStringLiteral("the source is missing, unreadable or empty")}};
    src.remove(QRegularExpression(QStringLiteral("/\\*.*?\\*/"),
                                  QRegularExpression::DotMatchesEverythingOption));
    src.remove(QRegularExpression(QStringLiteral("//[^\n]*")));

    DeviceCandidates c;
    const QRegularExpression type(QStringLiteral("\\bAV_HWDEVICE_TYPE_(\\w+)"));
    const QRegularExpression create(QStringLiteral("\\bav_hwdevice_ctx_create\\w*\\s*\\("));
    for (auto it = create.globalMatch(src); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        const qsizetype end = src.indexOf(QLatin1Char(';'), m.capturedEnd());
        const QString call = src.mid(m.capturedStart(), end < 0 ? -1 : end - m.capturedStart());
        const QRegularExpressionMatch t = type.match(call);
        if (t.hasMatch())
            c.types << t.captured(1).toUpper();
        else
            c.faults << QStringLiteral("a device is created without a literal type: ") + call.simplified();
    }
    if (c.types.isEmpty() && c.faults.isEmpty())
        c.faults << QStringLiteral("it creates no hardware device at all");
    for (const char *dynamic : {"av_hwdevice_find_type_by_name", "av_hwdevice_iterate_types"})
        if (src.contains(QLatin1String(dynamic)))
            c.faults << QStringLiteral("it chooses a device type at run time: ") + QLatin1String(dynamic);
    if (src.contains(QLatin1String("vdpau"), Qt::CaseInsensitive))
        c.faults << QStringLiteral("it names VDPAU");
    return c;
}

// The source with its comments blanked to spaces (offsets kept) and its string and character
// literals left alone, so a comment selects nothing and a "//" inside a string hides nothing.
static QString withoutComments(const QString &src) {
    static const QRegularExpression token(
        QStringLiteral("\"(?:[^\"\\\\\\n]|\\\\.)*\"|(?<!\\w)'(?:[^'\\\\\\n]|\\\\.)*'|//[^\\n]*|/\\*.*?(?:\\*/|$)"),
        QRegularExpression::DotMatchesEverythingOption);
    QString out = src;
    for (auto it = token.globalMatch(src); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        if (m.captured(0).startsWith(QLatin1Char('/')))
            out.replace(m.capturedStart(), m.capturedLength(), QString(m.capturedLength(), QLatin1Char(' ')));
    }
    return out;
}

// The Qt Multimedia types a reported (unverified) CVE-2026-118968 names for crafted WAV input:
// QSoundEffect, QAudioDecoder and the spatial audio types. Remora plays only PCM it decoded itself.
static const QStringList kWavAudioTypes = {
    QStringLiteral("QSoundEffect"), QStringLiteral("QAudioDecoder"), QStringLiteral("QAudioEngine"),
    QStringLiteral("QSpatialSound"), QStringLiteral("QAmbientSound")};

// Each of those types a text names outside its comments, as a whole identifier or as its lowercase
// header (qsoundeffect.h), in order of appearance. A longer identifier holding one is not a hit.
static QStringList wavAudioTypesIn(const QString &text) {
    static const QRegularExpression type([] {
        QStringList headers;
        for (const QString &t : kWavAudioTypes) headers << t.toLower();
        return QStringLiteral("(?<![\\w$])(?:(%1)(?![\\w$])|(%2)\\.h\\b)")
            .arg(kWavAudioTypes.join(QLatin1Char('|')), headers.join(QLatin1Char('|')));
    }());
    QStringList found;
    for (auto it = type.globalMatch(withoutComments(text)); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        if (m.capturedLength(1) > 0) {
            found << m.captured(1);
        } else {
            for (const QString &t : kWavAudioTypes)
                if (t.toLower() == m.captured(2)) found << t;
        }
    }
    return found;
}

// Every regular file under a directory, recursively (hidden ones too), with what each names of
// those types. A file that cannot be read is listed as such rather than read as clean.
struct TreeScan {
    QStringList files;       // relative to the root
    QStringList hits;        // "file: Type"
    QStringList unreadable;  // relative to the root
    QHash<QString, QString> text;
};

static TreeScan scanTreeForWavAudioTypes(const QString &root) {
    TreeScan s;
    const QDir base(root);
    QDirIterator it(root, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        const QString rel = base.relativeFilePath(path);
        s.files << rel;
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) {
            s.unreadable << rel;
            continue;
        }
        const QString text = QString::fromUtf8(f.readAll());
        s.text.insert(rel, text);
        for (const QString &t : wavAudioTypesIn(text)) s.hits << rel + QStringLiteral(": ") + t;
    }
    s.files.sort();
    return s;
}

// The hardware device types the desktop mirror's decoder (src/mirror/Decoder.cpp) can select,
// read from the source itself. Its devices are created in one funnel, Decoder::tryHwDevice(int
// type, ...), from the type it is handed, so the candidates are the AV_HWDEVICE_TYPE_ constant at
// each call into it, plus any device created directly with a literal type. A call or a creation
// whose type is not such a constant, a funnel that is missing or creates nothing, VDPAU as a
// candidate, and a source that selects nothing are each a fault, so an absence never reads clean.
static DeviceCandidates mirrorDecoderDeviceCandidates(const QByteArray &bytes) {
    const QString src = withoutComments(QString::fromUtf8(bytes));
    if (src.trimmed().isEmpty()) return {{}, {QStringLiteral("the source is missing, unreadable or empty")}};
    DeviceCandidates c;
    const QRegularExpression literalType(QStringLiteral("^\\s*AV_HWDEVICE_TYPE_(\\w+)\\s*$"));

    // the funnel's definition, its type parameter, and its body up to the closing brace at column 0
    const QRegularExpressionMatch def =
        QRegularExpression(QStringLiteral("\\bDecoder::(tryHwDevice)\\s*\\(\\s*int\\s+(\\w+)\\s*,")).match(src);
    const qsizetype bodyTo = def.hasMatch() ? src.indexOf(QLatin1String("\n}"), def.capturedEnd()) : -1;
    if (bodyTo < 0) c.faults << QStringLiteral("Decoder::tryHwDevice(int type, ...) was not found");

    // every device creation; the type is every variant's second argument
    bool funnelCreates = false;
    const QRegularExpression create(QStringLiteral("\\bav_hwdevice_ctx_create\\w*\\s*\\("));
    const QRegularExpression createArgs(QStringLiteral("[^,;]*,([^,;]*),"));
    for (auto it = create.globalMatch(src); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        const QRegularExpressionMatch a =
            createArgs.match(src, m.capturedEnd(), QRegularExpression::NormalMatch,
                             QRegularExpression::AnchorAtOffsetMatchOption);
        const QString type = a.hasMatch() ? a.captured(1) : QString();
        if (const QRegularExpressionMatch t = literalType.match(type); t.hasMatch())
            c.types << t.captured(1).toUpper();
        else if (bodyTo >= 0 && m.capturedStart() > def.capturedEnd() && m.capturedStart() < bodyTo &&
                 type.simplified().remove(QLatin1Char(' ')) ==
                     QStringLiteral("AVHWDeviceType(%1)").arg(def.captured(2)))
            funnelCreates = true;
        else
            c.faults << QStringLiteral("a device is created with a type chosen elsewhere: ") +
                            src.mid(m.capturedStart(), 80).simplified();
    }
    if (def.hasMatch() && !funnelCreates)
        c.faults << QStringLiteral("tryHwDevice does not create the device it is handed");

    // every other mention of the funnel is a call whose first argument is a literal type
    const QRegularExpression funnel(QStringLiteral("\\btryHwDevice\\b"));
    const QRegularExpression firstArg(QStringLiteral("\\s*\\(([^,()]*)[,)]"));
    for (auto it = funnel.globalMatch(src); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        if (def.hasMatch() && m.capturedStart() == def.capturedStart(1)) continue;  // the definition
        const QRegularExpressionMatch a =
            firstArg.match(src, m.capturedEnd(), QRegularExpression::NormalMatch,
                           QRegularExpression::AnchorAtOffsetMatchOption);
        const QRegularExpressionMatch t = literalType.match(a.hasMatch() ? a.captured(1) : QString());
        if (t.hasMatch())
            c.types << t.captured(1).toUpper();
        else
            c.faults << QStringLiteral("tryHwDevice is used without a literal device type: ") +
                            src.mid(m.capturedStart(), 80).simplified();
    }

    if (c.types.isEmpty()) c.faults << QStringLiteral("it selects no hardware device at all");
    if (c.types.contains(QStringLiteral("VDPAU")))
        c.faults << QStringLiteral("VDPAU is a device candidate");
    return c;
}

static QString codeOnly(const QString &src);

// The body of the first definition of `name` in `code` (comments and literals already blanked),
// between its braces; nothing when there is no such definition or it is not closed.
static std::optional<QString> definitionBody(const QString &code, const QString &name) {
    const QRegularExpressionMatch def =
        QRegularExpression(QStringLiteral("\\b%1\\s*\\([^;{}]*\\)\\s*\\{").arg(QRegularExpression::escape(name)))
            .match(code);
    if (!def.hasMatch()) return std::nullopt;
    int depth = 1;
    for (qsizetype i = def.capturedEnd(); i < code.size(); i++) {
        if (code.at(i) == QLatin1Char('{')) depth++;
        else if (code.at(i) == QLatin1Char('}') && --depth == 0)
            return code.mid(def.capturedEnd(), i - def.capturedEnd());
    }
    return std::nullopt;
}

// Every return statement in a body, in order: the condition of an `if` directly guarding it (empty
// when there is none) and the returned expression, each with its whitespace simplified.
static QList<std::pair<QString, QString>> returnedValues(const QString &body) {
    static const QRegularExpression ret(QStringLiteral("(?:\\bif\\s*\\(([^\\n]*?)\\)\\s*)?\\breturn\\b([^;]*);"));
    QList<std::pair<QString, QString>> out;
    for (auto it = ret.globalMatch(body); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        out.append({m.captured(1).simplified(), m.captured(2).simplified()});
    }
    return out;
}

// What a decoder's get_format callback can hand back, read from the source itself: the callback
// named in its `get_format =` assignment, and every expression that callback returns. Anything
// that would let another format through is a fault, and so is a source with no callback found,
// so that absence never reads as clean. Comments are blanked first: they return nothing.
struct GetFormatReading {
    QString callback;
    QStringList returns;
    QStringList faults;
};

static GetFormatReading getFormatCallback(const QByteArray &bytes) {
    GetFormatReading r;
    const QString text = QString::fromUtf8(bytes);
    if (text.trimmed().isEmpty()) return {{}, {}, {QStringLiteral("the source is missing, unreadable or empty")}};
    if (withoutComments(text).contains(QLatin1String("vdpau"), Qt::CaseInsensitive))
        r.faults << QStringLiteral("it names VDPAU");
    const QString code = codeOnly(text);
    const QRegularExpressionMatch set =
        QRegularExpression(QStringLiteral("->\\s*get_format\\s*=\\s*&?\\s*(\\w+)\\s*;")).match(code);
    if (!set.hasMatch()) {
        r.faults << QStringLiteral("no get_format callback is set");
        return r;
    }
    r.callback = set.captured(1);
    if (!definitionBody(code, r.callback))
        r.faults << QStringLiteral("the get_format callback's definition was not found: ") + r.callback;
    return r;
}

// remora-frame-decoder.c's callback may return only AV_PIX_FMT_VAAPI or AV_PIX_FMT_NONE.
static GetFormatReading frameDecoderGetFormat(const QByteArray &bytes) {
    GetFormatReading r = getFormatCallback(bytes);
    const std::optional<QString> body = r.callback.isEmpty()
                                            ? std::nullopt
                                            : definitionBody(codeOnly(QString::fromUtf8(bytes)), r.callback);
    if (!body) return r;
    for (const auto &[guard, value] : returnedValues(*body)) {
        r.returns << value;
        if (value != QLatin1String("AV_PIX_FMT_VAAPI") && value != QLatin1String("AV_PIX_FMT_NONE"))
            r.faults << QStringLiteral("get_format can return ") + value;
    }
    if (r.returns.isEmpty()) r.faults << QStringLiteral("get_format returns nothing");
    return r;
}

// src/mirror/Decoder.cpp's callback may return only the format stored in hwPixFmt_ (its opaque),
// AV_PIX_FMT_NONE, or the first offered format not flagged AV_PIX_FMT_FLAG_HWACCEL; and hwPixFmt_
// may hold only the CUDA, D3D11 or VA-API surface format.
static GetFormatReading mirrorGetFormat(const QByteArray &bytes) {
    GetFormatReading r = getFormatCallback(bytes);
    const QString code = codeOnly(QString::fromUtf8(bytes));
    const std::optional<QString> body = r.callback.isEmpty() ? std::nullopt : definitionBody(code, r.callback);
    if (!body) return r;

    if (!code.contains(QRegularExpression(QStringLiteral("->\\s*opaque\\s*=\\s*&\\s*hwPixFmt_\\s*;"))))
        r.faults << QStringLiteral("the callback's opaque is not &hwPixFmt_");
    if (!body->contains(QRegularExpression(QStringLiteral("\\bwant\\s*=[^;]*->\\s*opaque\\b"))))
        r.faults << QStringLiteral("the callback's wanted format is not read from its opaque");
    // the software fallback: the variable of the loop that skips every hwaccel format
    const QRegularExpressionMatch skip =
        QRegularExpression(QStringLiteral("\\bfor\\s*\\(\\s*;\\s*(\\w+)\\[1\\]\\s*!=\\s*AV_PIX_FMT_NONE\\s*;\\s*\\+\\+\\1\\s*\\)"
                                          "\\s*\\{[^{}]*!\\s*\\(\\s*\\w+->flags\\s*&\\s*AV_PIX_FMT_FLAG_HWACCEL\\s*\\)\\s*\\)"
                                          "\\s*break\\s*;"))
            .match(*body);
    if (!skip.hasMatch()) r.faults << QStringLiteral("the software fallback does not skip hwaccel formats");

    const QRegularExpression wanted(QStringLiteral("^(\\*?\\w+)\\s*==\\s*want$"));
    for (const auto &[guard, value] : returnedValues(*body)) {
        r.returns << value;
        const QRegularExpressionMatch g = wanted.match(guard);
        const bool ok = value == QLatin1String("AV_PIX_FMT_NONE") || (g.hasMatch() && value == g.captured(1)) ||
                        (guard.isEmpty() && skip.hasMatch() && value == QLatin1Char('*') + skip.captured(1));
        if (!ok)
            r.faults << QStringLiteral("get_format can return ") + value +
                            (guard.isEmpty() ? QString() : QStringLiteral(" when ") + guard);
    }
    if (r.returns.isEmpty()) r.faults << QStringLiteral("get_format returns nothing");

    // what the wanted format can be
    QStringList held;
    const QRegularExpression assign(QStringLiteral("\\bhwPixFmt_\\s*=(?!=)\\s*([^;]*);"));
    for (auto it = assign.globalMatch(code); it.hasNext();) {
        const QString value = it.next().captured(1).simplified();
        held << value;
        if (!QStringList{QStringLiteral("AV_PIX_FMT_CUDA"), QStringLiteral("AV_PIX_FMT_D3D11"),
                         QStringLiteral("AV_PIX_FMT_VAAPI")}
                 .contains(value))
            r.faults << QStringLiteral("hwPixFmt_ can hold ") + value;
    }
    if (held.isEmpty()) r.faults << QStringLiteral("hwPixFmt_ is never set");
    return r;
}

// `text` with the one occurrence of `from` replaced; nothing unless it occurs exactly once.
static std::optional<QString> replacedOnce(const QString &text, const QString &from, const QString &to) {
    if (text.count(from) != 1) return std::nullopt;
    return QString(text).replace(from, to);
}

// `text` with `insert` added after the line holding the one occurrence of `anchor`.
static std::optional<QString> insertedAfterLine(const QString &text, const QString &anchor, const QString &insert) {
    if (text.count(anchor) != 1) return std::nullopt;
    const qsizetype end = text.indexOf(QLatin1Char('\n'), text.indexOf(anchor));
    if (end < 0) return std::nullopt;
    return QString(text).insert(end + 1, insert);
}

// The filters a C source builds into an FFmpeg filter graph, read from the source itself: every
// name it hands avfilter_get_by_name, and every graph description it hands a parse call
// (avfilter_graph_parse, _parse2, _parse_ptr, avfilter_graph_segment_parse), in source order.
// Comments are blanked first, so neither a call nor a filter written in one counts. Anything that
// would let a filter escape that reading is a fault: a name or description that is not a plain
// string literal, a lookup or parse function used other than as a call, a call left unclosed. So
// is any of the routes for commands sent to a running graph — the zmq, azmq, sendcmd and
// asendcmd filters, named in any case, and any use of avfilter_graph_send_command or
// avfilter_process_command — and so are the deflicker, colorchannelmixer and dynaudnorm filters in any case,
// a filter chosen by av_filter_iterate and a source that looks up no filter at all, so that
// absence never reads as clean.
struct FilterGraphUse {
    QStringList names;
    QStringList descriptions;
    QStringList faults;
};

// the source with comments and string and character literals all blanked to spaces (offsets kept)
static QString codeOnly(const QString &src) {
    static const QRegularExpression token(
        QStringLiteral("\"(?:[^\"\\\\\\n]|\\\\.)*\"|(?<!\\w)'(?:[^'\\\\\\n]|\\\\.)*'|//[^\\n]*|/\\*.*?(?:\\*/|$)"),
        QRegularExpression::DotMatchesEverythingOption);
    QString out = src;
    for (auto it = token.globalMatch(src); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        out.replace(m.capturedStart(), m.capturedLength(), QString(m.capturedLength(), QLatin1Char(' ')));
    }
    return out;
}

// What keeps the recorder a remuxer: its source (Recorder.cpp and Recorder.h, comments ignored)
// looks up and opens no FFmpeg encoder and names no V4L2 M2M one. A missing or empty file, or a
// Recorder.cpp whose code defines no Recorder member (one named only in a comment or a string is
// not defined), is a fault too, so absence never reads as clean.
static QStringList recorderSourceFaults(const QByteArray &cppBytes, const QByteArray &hBytes) {
    const QString cpp = withoutComments(QString::fromUtf8(cppBytes));
    const QString h = withoutComments(QString::fromUtf8(hBytes));
    if (cpp.trimmed().isEmpty() || h.trimmed().isEmpty())
        return {QStringLiteral("the source is missing, unreadable or empty")};
    QStringList faults;
    static const QRegularExpression member(QStringLiteral("\\bRecorder::~?\\w+\\s*\\([^;{}]*\\)[^;{}]*\\{"));
    if (!codeOnly(cpp).contains(member))
        faults << QStringLiteral("Recorder.cpp defines no Recorder member");
    const QString code = cpp + QLatin1Char('\n') + h;
    static const QRegularExpression opens(QStringLiteral("\\b(avcodec_find_encoder\\w*|avcodec_open2)\\s*\\("));
    for (auto it = opens.globalMatch(code); it.hasNext();)
        faults << QStringLiteral("it calls %1").arg(it.next().captured(1));
    static const QRegularExpression m2m(QStringLiteral("\\w*_v4l2m2m\\b"), QRegularExpression::CaseInsensitiveOption);
    for (auto it = m2m.globalMatch(code); it.hasNext();)
        faults << QStringLiteral("it names %1").arg(it.next().captured(0));
    return faults;
}

// The encoder names the Windows host agent's encoderCandidates() offers, read from WinStream.cpp
// (comments ignored): every string literal in the function's body. A source without the definition,
// or a body naming no encoder (a name of the codec_backend form), is a fault, so a rename or a
// move fails rather than passing for want of anything to find.
struct WinEncoderCandidates {
    QStringList names;
    QStringList faults;
};

static WinEncoderCandidates winEncoderCandidates(const QByteArray &bytes) {
    WinEncoderCandidates c;
    const QString text = QString::fromUtf8(bytes);
    // the definition is found with literals blanked, so a brace in one ends nothing; the return
    // type and the opening brace tell it from a declaration and from a call heading a loop
    const QString bare = codeOnly(text);
    const QRegularExpressionMatch def =
        QRegularExpression(QStringLiteral("\\bQStringList\\s+encoderCandidates\\s*\\([^;{}]*\\)\\s*\\{")).match(bare);
    const std::optional<QString> body =
        def.hasMatch() ? definitionBody(bare.mid(def.capturedStart()), QStringLiteral("encoderCandidates"))
                       : std::nullopt;
    if (!body) {
        c.faults << QStringLiteral("no encoderCandidates() definition");
        return c;
    }
    // the same span with its literals kept: both texts keep the source's offsets
    const QString kept = withoutComments(text).mid(def.capturedEnd(), body->size());
    static const QRegularExpression literal(QStringLiteral("\"((?:[^\"\\\\\\n]|\\\\.)*)\""));
    for (auto it = literal.globalMatch(kept); it.hasNext();) c.names << it.next().captured(1);
    static const QRegularExpression encoderName(QStringLiteral("^\\w+_\\w+$"));
    if (c.names.filter(encoderName).isEmpty())
        c.faults << QStringLiteral("encoderCandidates() names no encoder");
    for (const QString &n : c.names)
        if (n.trimmed().toLower().endsWith(QLatin1String("_v4l2m2m")))
            c.faults << QStringLiteral("encoderCandidates() offers %1, a V4L2 M2M encoder").arg(n);
    return c;
}

// A call's top-level arguments, read from `code` (comments blanked, literals kept) starting at the
// opening parenthesis `open`. `bare` is the same text with its literals blanked too, so a comma or
// parenthesis inside a literal splits nothing. Nothing when the call is not closed.
static std::optional<QStringList> callArguments(const QString &code, const QString &bare, qsizetype open) {
    QStringList args;
    int depth = 0;
    qsizetype from = open + 1;
    for (qsizetype i = open; i < code.size(); i++) {
        if (bare.at(i) == QLatin1Char(' ') && code.at(i) != QLatin1Char(' ')) continue;  // in a literal
        const QChar c = code.at(i);
        if (c == QLatin1Char('(') || c == QLatin1Char('[') || c == QLatin1Char('{')) {
            depth++;
        } else if (c == QLatin1Char(')') || c == QLatin1Char(']') || c == QLatin1Char('}')) {
            if (--depth == 0) {
                args << code.mid(from, i - from).trimmed();
                return args;
            }
        } else if (c == QLatin1Char(',') && depth == 1) {
            args << code.mid(from, i - from).trimmed();
            from = i + 1;
        } else if (c == QLatin1Char(';') && depth > 0) {
            break;
        }
    }
    return std::nullopt;
}

static FilterGraphUse filterGraphUse(const QByteArray &bytes) {
    const QString code = withoutComments(QString::fromUtf8(bytes));
    if (code.trimmed().isEmpty()) return {{}, {}, {QStringLiteral("the source is missing, unreadable or empty")}};
    const QString bare = codeOnly(code);
    FilterGraphUse u;
    // one or more adjacent string literals (C concatenates them), and nothing else
    const QRegularExpression literals(QStringLiteral("^(?:\\s*\"(?:[^\"\\\\\\n]|\\\\.)*\")+\\s*$"));
    const QRegularExpression piece(QStringLiteral("\"((?:[^\"\\\\\\n]|\\\\.)*)\""));
    auto literalText = [&](const QString &arg) -> std::optional<QString> {
        if (!literals.match(arg).hasMatch()) return std::nullopt;
        QString text;
        for (auto it = piece.globalMatch(arg); it.hasNext();) text += it.next().captured(1);
        return text;
    };
    auto fault = [&](const QString &what, qsizetype at) {
        u.faults << what + QStringLiteral(": ") + code.mid(at, 80).simplified();
    };

    const QRegularExpression use(QStringLiteral(
        "(?<![\\w$])(avfilter_get_by_name|avfilter_graph_parse(?:2|_ptr)?|avfilter_graph_segment_parse)"
        "(?![\\w$])"));
    const QRegularExpression open(QStringLiteral("\\s*\\("));
    for (auto it = use.globalMatch(bare); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        const QRegularExpressionMatch p = open.match(bare, m.capturedEnd(), QRegularExpression::NormalMatch,
                                                     QRegularExpression::AnchorAtOffsetMatchOption);
        if (!p.hasMatch()) {
            fault(QStringLiteral("it uses %1 other than as a call").arg(m.captured(1)), m.capturedStart());
            continue;
        }
        const std::optional<QStringList> args = callArguments(code, bare, p.capturedEnd() - 1);
        if (!args) {
            fault(QStringLiteral("a %1 call is not closed").arg(m.captured(1)), m.capturedStart());
            continue;
        }
        const bool lookup = m.captured(1) == QLatin1String("avfilter_get_by_name");
        // a lookup's only argument is the name; every parse call's second is the description
        const qsizetype index = lookup ? 0 : 1;
        const std::optional<QString> text =
            args->size() > index ? literalText(args->at(index)) : std::nullopt;
        if (lookup && text && QRegularExpression(QStringLiteral("^\\w+$")).match(*text).hasMatch())
            u.names << *text;
        else if (lookup)
            fault(QStringLiteral("a filter is looked up by a name that is not a plain literal"), m.capturedStart());
        else if (text)
            u.descriptions << *text;
        else
            fault(QStringLiteral("a graph is parsed from a description that is not a literal"), m.capturedStart());
    }
    if (u.names.isEmpty()) u.faults << QStringLiteral("it looks up no filter at all");

    // the command routes, then the filters named in libavfilter memory-safety reports
    static const QStringList forbiddenFilters = {
        QStringLiteral("zmq"),       QStringLiteral("azmq"),     QStringLiteral("sendcmd"),
        QStringLiteral("asendcmd"),  QStringLiteral("deflicker"), QStringLiteral("colorchannelmixer"),
        QStringLiteral("dynaudnorm")};
    for (const QString &s : u.names + u.descriptions)
        for (const QString &f : forbiddenFilters)
            if (s.contains(f, Qt::CaseInsensitive))
                u.faults << QStringLiteral("its graph has a %1 filter: \"%2\"").arg(f, s);
    const QRegularExpression command(
        QStringLiteral("(?<![\\w$])(avfilter_graph_send_command|avfilter_process_command)(?![\\w$])"));
    for (auto it = command.globalMatch(bare); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        fault(QStringLiteral("it sends commands to a running graph"), m.capturedStart());
    }
    const QRegularExpression iterate(QStringLiteral("(?<![\\w$])av_filter_iterate(?![\\w$])"));
    if (const QRegularExpressionMatch m = iterate.match(bare); m.hasMatch())
        fault(QStringLiteral("it chooses a filter at run time"), m.capturedStart());
    return u;
}

// The output formats (muxers) a C or C++ source picks, read from the source itself: every
// avformat_alloc_output_context2 and av_guess_format call, in source order, as the format name it
// passes or as a guess from the file name it passes. Comments are blanked first. A fault is any
// route to the nut or image2 muxers (image2pipe shares image2's writer; img2 is its source's name)
// that the reading would not show as such: one of those names as a literal anywhere in the code, a
// literal file name whose extension FFmpeg guesses as one of them, a format name that is not a
// plain literal or null, an AVOutputFormat passed in, a picking function used other than as a call
// or left unclosed, an oformat assigned directly, or muxers iterated at run time.
struct MuxerChoices {
    QStringList picks;
    QStringList faults;
};

static const QStringList kAvoidedMuxers = {QStringLiteral("nut"), QStringLiteral("image2"),
                                           QStringLiteral("image2pipe"), QStringLiteral("img2")};
// the nut extension, every extension FFmpeg's image2 muxer claims (libavformat 62's list), and webp
static const QStringList kAvoidedMuxerExtensions = {
    QStringLiteral("nut"),    QStringLiteral("png"),  QStringLiteral("jpg"),   QStringLiteral("jpeg"),
    QStringLiteral("bmp"),    QStringLiteral("tif"),  QStringLiteral("tiff"),  QStringLiteral("ppm"),
    QStringLiteral("pgm"),    QStringLiteral("dpx"),  QStringLiteral("exr"),   QStringLiteral("tga"),
    QStringLiteral("webp"),   QStringLiteral("jp2"),  QStringLiteral("j2k"),   QStringLiteral("sgi"),
    QStringLiteral("jls"),    QStringLiteral("jxs"),  QStringLiteral("jxl"),   QStringLiteral("ljpg"),
    QStringLiteral("pam"),    QStringLiteral("pbm"),  QStringLiteral("pcx"),   QStringLiteral("pfm"),
    QStringLiteral("pgmyuv"), QStringLiteral("phm"),  QStringLiteral("j2c"),   QStringLiteral("xwd"),
    QStringLiteral("sun"),    QStringLiteral("ras"),  QStringLiteral("rs"),    QStringLiteral("im1"),
    QStringLiteral("im8"),    QStringLiteral("im24"), QStringLiteral("sunras"), QStringLiteral("vbn"),
    QStringLiteral("xbm"),    QStringLiteral("xface"), QStringLiteral("pix"),  QStringLiteral("y"),
    QStringLiteral("avif"),   QStringLiteral("qoi"),  QStringLiteral("hdr"),   QStringLiteral("wbmp")};

// one or more adjacent C string literals (concatenated), and nothing else; their text, escapes kept
static std::optional<QString> cLiteralText(const QString &arg) {
    static const QRegularExpression literals(QStringLiteral("^(?:\\s*\"(?:[^\"\\\\\\n]|\\\\.)*\")+\\s*$"));
    static const QRegularExpression piece(QStringLiteral("\"((?:[^\"\\\\\\n]|\\\\.)*)\""));
    if (!literals.match(arg).hasMatch()) return std::nullopt;
    QString text;
    for (auto it = piece.globalMatch(arg); it.hasNext();) text += it.next().captured(1);
    return text;
}

static bool isNullArgument(const QString &arg) {
    return arg == QLatin1String("NULL") || arg == QLatin1String("nullptr") || arg == QLatin1String("0");
}

static MuxerChoices muxerChoices(const QByteArray &bytes) {
    const QString code = withoutComments(QString::fromUtf8(bytes));
    const QString bare = codeOnly(code);
    MuxerChoices c;
    auto fault = [&](const QString &what, qsizetype at) {
        c.faults << what + QStringLiteral(": ") + code.mid(at, 80).simplified();
    };
    auto avoidedExtension = [](const QString &file) {
        static const QRegularExpression suffix(QStringLiteral("\\.(\\w+)\\s*$"));
        const QRegularExpressionMatch m = suffix.match(file);
        return m.hasMatch() && kAvoidedMuxerExtensions.contains(m.captured(1).toLower());
    };
    static const QRegularExpression plainName(QStringLiteral("^\\w+$"));
    const QRegularExpression use(QStringLiteral(
        "(?<![\\w$])(avformat_alloc_output_context2|av_guess_format|av_muxer_iterate|av_oformat_next)(?![\\w$])"));
    const QRegularExpression open(QStringLiteral("\\s*\\("));
    for (auto it = use.globalMatch(bare); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        const QString fn = m.captured(1);
        if (fn == QLatin1String("av_muxer_iterate") || fn == QLatin1String("av_oformat_next")) {
            fault(QStringLiteral("it chooses a muxer at run time"), m.capturedStart());
            continue;
        }
        const QRegularExpressionMatch p = open.match(bare, m.capturedEnd(), QRegularExpression::NormalMatch,
                                                     QRegularExpression::AnchorAtOffsetMatchOption);
        if (!p.hasMatch()) {
            fault(QStringLiteral("it uses %1 other than as a call").arg(fn), m.capturedStart());
            continue;
        }
        const std::optional<QStringList> args = callArguments(code, bare, p.capturedEnd() - 1);
        if (!args) {
            fault(QStringLiteral("a %1 call is not closed").arg(fn), m.capturedStart());
            continue;
        }
        // alloc takes (ctx, oformat, format_name, filename); a guess takes (short_name, filename, mime)
        const bool alloc = fn == QLatin1String("avformat_alloc_output_context2");
        const qsizetype nameAt = alloc ? 2 : 0;
        if (args->size() <= nameAt + 1) {
            fault(QStringLiteral("a %1 call has too few arguments").arg(fn), m.capturedStart());
            continue;
        }
        if (alloc && !isNullArgument(args->at(1))) {
            fault(QStringLiteral("a muxer is passed in as an AVOutputFormat"), m.capturedStart());
            continue;
        }
        const QString name = args->at(nameAt);
        const QString file = args->at(nameAt + 1);
        const std::optional<QString> nameText = cLiteralText(name);
        const std::optional<QString> fileText = cLiteralText(file);
        if (fileText && avoidedExtension(*fileText))
            fault(QStringLiteral("a file name FFmpeg guesses as nut or image2"), m.capturedStart());
        if (isNullArgument(name) && isNullArgument(file)) {
            fault(QStringLiteral("a muxer is guessed from neither a name nor a file"), m.capturedStart());
        } else if (isNullArgument(name)) {
            c.picks << fn + (fileText ? QStringLiteral(" guessed from \"%1\"").arg(*fileText)
                                      : QStringLiteral(" guessed from the file name"));
        } else if (nameText && plainName.match(*nameText).hasMatch()) {
            c.picks << fn + QStringLiteral(" \"%1\"").arg(*nameText);
            if (kAvoidedMuxers.contains(nameText->toLower()))
                fault(QStringLiteral("it picks the %1 muxer").arg(nameText->toLower()), m.capturedStart());
        } else {
            fault(QStringLiteral("a muxer is named by something other than a plain literal"), m.capturedStart());
        }
    }
    const QRegularExpression assign(QStringLiteral("(?<![\\w$])oformat\\s*=(?!=)"));
    for (auto it = assign.globalMatch(bare); it.hasNext();)
        fault(QStringLiteral("an output format is assigned directly"), it.next().capturedStart());
    // the avoided names as a literal anywhere in the code: an argv such as -f nut, a table
    static const QRegularExpression literal(
        QStringLiteral("\"((?:[^\"\\\\\\n]|\\\\.)*)\"|(?<!\\w)'(?:[^'\\\\\\n]|\\\\.)*'"));
    for (auto it = literal.globalMatch(code); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        if (!m.captured(0).startsWith(QLatin1Char('"'))) continue;
        const QString s = m.captured(1).trimmed().toLower();
        if (kAvoidedMuxers.contains(s)) fault(QStringLiteral("it names the %1 muxer").arg(s), m.capturedStart());
    }
    return c;
}

// Every C, C++ and Objective-C source under the given directories of a checkout, read with
// muxerChoices: each pick and fault prefixed with its file (relative to the root), and every
// string literal naming a default recording file (remora-rec-). A missing directory or an
// unreadable file is a fault, so absence never reads as clean.
struct MuxerTreeScan {
    int files = 0;
    QStringList picks;
    QStringList faults;
    QStringList recordingNames;
};

static MuxerTreeScan scanForMuxerChoices(const QString &root, const QStringList &dirs) {
    static const QStringList suffixes = {QStringLiteral("c"),   QStringLiteral("cc"), QStringLiteral("cpp"),
                                         QStringLiteral("cxx"), QStringLiteral("h"),  QStringLiteral("hh"),
                                         QStringLiteral("hpp"), QStringLiteral("m"),  QStringLiteral("mm")};
    static const QRegularExpression literal(QStringLiteral("\"((?:[^\"\\\\\\n]|\\\\.)*)\""));
    MuxerTreeScan s;
    const QDir base(root);
    for (const QString &dir : dirs) {
        if (!QFileInfo(base.filePath(dir)).isDir()) {
            s.faults << dir + QStringLiteral(": not a directory");
            continue;
        }
        QDirIterator it(base.filePath(dir), QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot,
                        QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString path = it.next();
            if (!suffixes.contains(QFileInfo(path).suffix().toLower())) continue;
            const QString rel = base.relativeFilePath(path);
            QFile f(path);
            if (!f.open(QIODevice::ReadOnly)) {
                s.faults << rel + QStringLiteral(": unreadable");
                continue;
            }
            s.files++;
            const QByteArray bytes = f.readAll();
            const MuxerChoices c = muxerChoices(bytes);
            for (const QString &p : c.picks) s.picks << rel + QStringLiteral(": ") + p;
            for (const QString &x : c.faults) s.faults << rel + QStringLiteral(": ") + x;
            const QString code = withoutComments(QString::fromUtf8(bytes));
            for (auto lit = literal.globalMatch(code); lit.hasNext();) {
                const QString text = lit.next().captured(1);
                if (text.contains(QLatin1String("remora-rec-"))) s.recordingNames << rel + QStringLiteral(": ") + text;
            }
        }
    }
    s.picks.sort();
    s.faults.sort();
    s.recordingNames.sort();
    return s;
}

static bool writeFile(const QString &path, const QByteArray &bytes) {
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
}

static int rezygiskStatuses(const QByteArray &prop) {
    for (const QByteArray &line : prop.split('\n'))
        if (line.startsWith("description=")) return int(line.count("[monitor started] "));
    return -1;
}

static QString rezygiskBootScript() {
    return QString::fromUtf8(readAll(
        sourcePath(QStringLiteral("vendor/source-build/features/zygisk_pif/50-rezygisk-pif.sh"))));
}

// The play_spoof boot script's module.prop reset, alone: its reset_module_prop function as the
// script defines it, run by /bin/sh on disposable files under a path with spaces in it. Nothing
// else in the script runs, no monitor starts, and nothing is executed from the fixture.
struct RezygiskFixture {
    QTemporaryDir tmp{QDir::tempPath() + QStringLiteral("/rezygisk fixture XXXXXX")};
    QByteArray clean;  // the image's own module.prop

    QString root() const { return tmp.path(); }
    QString mod() const { return root() + QStringLiteral("/module dir"); }
    QString prop() const { return mod() + QStringLiteral("/module.prop"); }
    QString baked() const { return root() + QStringLiteral("/baked copy/module.prop"); }

    bool setUp() {
        if (!tmp.isValid() || !root().contains(QLatin1Char(' '))) return false;
        for (const QString &d : {mod(), QFileInfo(baked()).path()})
            if (!QDir().mkpath(d)) return false;
        clean = readAll(sourcePath(
            QStringLiteral("vendor/source-build/features/zygisk_pif/rez-mod/module.prop")));
        return clean.contains("\ndescription=Standalone implementation of Zygisk.\n") &&
               writeFile(baked(), clean) && writeFile(prop(), clean);
    }

    // from the function's first line to its closing brace, as written
    static QString resetFunction() {
        const QStringList lines = rezygiskBootScript().split(QLatin1Char('\n'));
        const qsizetype from = lines.indexOf(QStringLiteral("reset_module_prop() {"));
        const qsizetype to = from < 0 ? -1 : lines.indexOf(QStringLiteral("}"), from);
        return to < 0 ? QString() : lines.mid(from, to - from + 1).join(QLatin1Char('\n'));
    }

    // The guest's mv takes -T; a host's base mv may not. This stands in for exactly the call the
    // reset makes, `mv -f -T <staged copy> <module.prop>`, as a rename of the pathname: a link at
    // module.prop is unlinked itself, never followed, and a directory there is refused rather than
    // moved into. Any other arguments, or paths outside the fixture's module directory, are
    // refused out loud, which fails the reset.
    static constexpr char kMvT[] =
        "mv() {\n"
        "  if [ \"$#\" -ne 4 ] || [ \"$1\" != -f ] || [ \"$2\" != -T ] ||\n"
        "     [ \"$4\" != \"$FIXTURE_MOD/module.prop\" ]; then\n"
        "    echo \"fixture mv: unexpected arguments: $*\" >&2; return 2\n"
        "  fi\n"
        "  case \"$3\" in\n"
        "    \"$FIXTURE_MOD\"/.module.prop.*) ;;\n"
        "    *) echo \"fixture mv: unexpected source: $3\" >&2; return 2 ;;\n"
        "  esac\n"
        "  if [ -L \"$4\" ]; then rm -f \"$4\" || return 1\n"
        "  elif [ -d \"$4\" ]; then echo \"fixture mv: $4 is a directory\" >&2; return 1\n"
        "  fi\n"
        "  command mv -f -- \"$3\" \"$4\"\n"
        "}\n";

    // One start's reset, the clean copy and the module directory passed as the script passes
    // them. `doubles` are shell functions standing in for a tool the reset calls: a function is
    // found before any command, so no PATH changes and nothing on disk is run. Returns what went
    // wrong, or nothing.
    QString reset(const QByteArray &doubles = {}) const {
        const QString fn = resetFunction();
        if (fn.isEmpty()) return QStringLiteral("the script no longer defines reset_module_prop");
        return runSh(fn + QLatin1Char('\n') + QString::fromUtf8(doubles) +
                     QStringLiteral("\nreset_module_prop \"$1\" \"$2\"\n"));
    }

    // `script` under /bin/sh with the mv stand-in defined first (a double may replace it), $1 the
    // clean copy and $2 the module directory
    QString runSh(const QString &script) const {
        QProcess p;
        p.start(QStringLiteral("/bin/sh"),
                {QStringLiteral("-c"),
                 QStringLiteral("FIXTURE_MOD=$2\n") + QLatin1String(kMvT) + script,
                 QStringLiteral("sh"), baked(), mod()});
        if (!p.waitForFinished(10000)) return QStringLiteral("the reset did not finish");
        const QString err = QString::fromUtf8(p.readAllStandardError());
        return p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0 && err.isEmpty()
                   ? QString()
                   : QStringLiteral("the reset failed: ") + err;
    }

    // what the monitor does once it is up: prepend its status to the description, in place
    bool monitorStarts() const {
        QByteArray bytes = readAll(prop());
        if (!bytes.contains("\ndescription=")) return false;
        bytes.replace("\ndescription=", "\ndescription=[monitor started] ");
        return writeFile(prop(), bytes);
    }

    // anything the reset staged and did not publish
    QStringList leftovers() const {
        return QDir(mod()).entryList({QStringLiteral(".module.prop.*")},
                                     QDir::AllEntries | QDir::Hidden | QDir::System);
    }
};

static constexpr QFileDevice::Permissions kMode0644 =
    QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser |
    QFileDevice::WriteUser | QFileDevice::ReadGroup | QFileDevice::ReadOther;
static constexpr QFileDevice::Permissions kMode0600 =
    QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser |
    QFileDevice::WriteUser;

static QFileDevice::Permissions modeOf(const QString &path) {
    return QFileInfo(path).permissions() & 0x7777;
}

// The first row with this key, or an empty row when there is none.
static PrereqResult rowByKey(const QVector<PrereqResult> &rows, const QString &key) {
    for (const PrereqResult &r : rows)
        if (r.key == key) return r;
    return PrereqResult{};
}

class TestPrereqs : public QObject {
    Q_OBJECT
private slots:
    // The row `remora check` and doctor's readiness section both print: a passing row shows no
    // remedy, a missing one points at it after two spaces and an arrow.
    void prereqRowTextIsPinned() {
        PrereqResult okRow;
        okRow.label = QStringLiteral("docker daemon");
        okRow.ok = true;
        okRow.remedy = QStringLiteral("start docker");
        PrereqResult missingRow;
        missingRow.label = QStringLiteral("adb");
        missingRow.ok = false;
        missingRow.remedy = QStringLiteral("install adb");

        QCOMPARE(formatPrereqRow(okRow), QStringLiteral("[  ok   ] docker daemon"));
        QCOMPARE(formatPrereqRow(missingRow), QStringLiteral("[MISSING] adb  → install adb"));
        // the arrow is U+2192, which the callers write to the terminal as UTF-8
        QCOMPARE(formatPrereqRow(missingRow).toUtf8(),
                 QByteArray("[MISSING] adb  \xE2\x86\x92 install adb"));

        // the callers' loop: one row per result, in input order, each ended by a newline
        const QVector<PrereqResult> rows{okRow, missingRow};
        QString text;
        for (const PrereqResult &r : rows) text += formatPrereqRow(r) + QLatin1Char('\n');
        QCOMPARE(text, QStringLiteral("[  ok   ] docker daemon\n[MISSING] adb  → install adb\n"));
        const QStringList lines = text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        QCOMPARE(lines.size(), 2);
        QVERIFY(lines.at(0).startsWith(QLatin1String("[  ok   ] ")));
        QVERIFY(lines.at(1).startsWith(QLatin1String("[MISSING] ")));

        // byte for byte what the callers' former inline stream writes produced
        for (const PrereqResult &r : rows) {
            QByteArray before, after;
            {
                QTextStream ts(&before);
                ts << (r.ok ? "[  ok   ] " : "[MISSING] ") << r.label;
                if (!r.ok) ts << "  → " << r.remedy;
                ts << "\n";
            }
            {
                QTextStream ts(&after);
                ts << formatPrereqRow(r) << "\n";
            }
            QCOMPARE(after, before);
        }

        // a missing row with no remedy still keeps the arrow, as the inline loops did
        missingRow.remedy.clear();
        QCOMPARE(formatPrereqRow(missingRow), QStringLiteral("[MISSING] adb  → "));
        // a label that contains the other marker is printed as given
        okRow.label = QStringLiteral("[MISSING] x");
        QCOMPARE(formatPrereqRow(okRow), QStringLiteral("[  ok   ] [MISSING] x"));
    }

    // bd remora-4mba: /data outlives the container, so the monitor's status piled up in the
    // persistent module.prop, one more per start. The boot script resets it from the baked copy.
    void rezygiskMonitorStartsFromTheBakedModuleProp() {
        SKIP_ON_WINDOWS("the boot script is POSIX sh run by the guest's init");
        RezygiskFixture f;
        QVERIFY(f.setUp());

        // two starts on the same persistent file: one status, the base description intact
        QCOMPARE(f.reset(), QString());
        QVERIFY(f.monitorStarts());
        QVERIFY2(rezygiskStatuses(readAll(f.prop())) == 1, readAll(f.prop()).constData());
        QCOMPARE(f.reset(), QString());
        QVERIFY(f.monitorStarts());
        const QByteArray second = readAll(f.prop());
        QCOMPARE(rezygiskStatuses(second), 1);
        QByteArray expected = f.clean;
        expected.replace("\ndescription=", "\ndescription=[monitor started] ");
        QCOMPARE(second, expected);  // every other line of module.prop as baked
        QVERIFY2(second.contains(
                     "\ndescription=[monitor started] Standalone implementation of Zygisk.\n"),
                 second.constData());
        QCOMPARE(readAll(f.baked()), f.clean);  // the baked source is only read
        QCOMPARE(modeOf(f.prop()), kMode0644);
        QCOMPARE(f.leftovers(), QStringList());

        // a module.prop that is a link is replaced, never written through to what it points at
        const QString victim = f.root() + QStringLiteral("/elsewhere");
        QVERIFY(writeFile(victim, "untouched\n"));
        QVERIFY(QFile::setPermissions(victim, kMode0600));
        QVERIFY(QFile::remove(f.prop()));
        QVERIFY(QFile::link(victim, f.prop()));
        QCOMPARE(f.reset(), QString());
        QVERIFY(!QFileInfo(f.prop()).isSymLink());
        QCOMPARE(readAll(f.prop()), f.clean);
        QCOMPARE(readAll(victim), QByteArray("untouched\n"));
        QCOMPARE(modeOf(victim), kMode0600);

        // ...as is a link to a directory, which is not moved into
        const QString elsewhereDir = f.root() + QStringLiteral("/elsewhere dir");
        QVERIFY(QDir().mkpath(elsewhereDir));
        QVERIFY(QFile::remove(f.prop()));
        QVERIFY(QFile::link(elsewhereDir, f.prop()));
        QCOMPARE(f.reset(), QString());
        QVERIFY(!QFileInfo(f.prop()).isSymLink());
        QCOMPARE(readAll(f.prop()), f.clean);
        QCOMPARE(QDir(elsewhereDir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden),
                 QStringList());
        QCOMPARE(f.leftovers(), QStringList());

        // ...and without the clean copy to reset from, the statuses pile up: the check above is
        // measuring the reset, not something the fixture does on its own
        QVERIFY(QFile::remove(f.baked()));
        for (int start = 1; start <= 2; ++start) {
            QCOMPARE(f.reset(), QString());
            QVERIFY(f.monitorStarts());
            QCOMPARE(rezygiskStatuses(readAll(f.prop())), start);
        }
        QCOMPARE(f.leftovers(), QStringList());
    }

    // The fixture's mv stand-in renames exactly the reset's call and refuses anything else, so the
    // cases above run the same on a host whose own mv has no -T.
    void rezygiskFixtureMvTakesOnlyTheResetsCall_data() {
        QTest::addColumn<QString>("call");
        QTest::addColumn<bool>("dirAtProp");
        QTest::addColumn<bool>("renamed");
        const QString stage = QStringLiteral("\"$FIXTURE_MOD/.module.prop.test\"");
        const QString prop = QStringLiteral("\"$FIXTURE_MOD/module.prop\"");
        QTest::newRow("the reset's call") << QStringLiteral("mv -f -T ") + stage + ' ' + prop
                                          << false << true;
        QTest::newRow("without -T") << QStringLiteral("mv -f ") + stage + ' ' + prop << false
                                    << false;
        QTest::newRow("an extra argument")
            << QStringLiteral("mv -f -T ") + stage + ' ' + prop + QStringLiteral(" x") << false
            << false;
        QTest::newRow("a source outside the module")
            << QStringLiteral("mv -f -T \"$1\" ") + prop << false << false;
        QTest::newRow("another destination")
            << QStringLiteral("mv -f -T ") + stage + QStringLiteral(" \"$FIXTURE_MOD/module.prop2\"")
            << false << false;
        QTest::newRow("a directory at module.prop")
            << QStringLiteral("mv -f -T ") + stage + ' ' + prop << true << false;
    }
    void rezygiskFixtureMvTakesOnlyTheResetsCall() {
        SKIP_ON_WINDOWS("the boot script is POSIX sh run by the guest's init");
        QFETCH(QString, call);
        QFETCH(bool, dirAtProp);
        QFETCH(bool, renamed);
        RezygiskFixture f;
        QVERIFY(f.setUp());
        const QString staged = f.mod() + QStringLiteral("/.module.prop.test");
        QVERIFY(writeFile(staged, "staged\n"));
        if (dirAtProp) {
            QVERIFY(QFile::remove(f.prop()));
            QVERIFY(QDir().mkpath(f.prop()));
        }

        const QString err = f.runSh(call + QLatin1Char('\n'));
        QCOMPARE(err.isEmpty(), renamed);
        QCOMPARE(QFileInfo::exists(staged), !renamed);
        QCOMPARE(readAll(f.baked()), f.clean);
        QVERIFY(!QFileInfo::exists(f.mod() + QStringLiteral("/module.prop2")));
        if (dirAtProp) {
            QVERIFY(QFileInfo(f.prop()).isDir());
            QCOMPARE(QDir(f.prop()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden),
                     QStringList());
        } else {
            QCOMPARE(readAll(f.prop()), renamed ? QByteArray("staged\n") : f.clean);
        }
    }

    // The reset sits where it did, run on the image's copy just before the unchanged launch.
    void rezygiskResetRunsJustBeforeTheMonitorLaunch() {
        const QStringList lines = rezygiskBootScript().split(QLatin1Char('\n'));
        QVERIFY(lines.contains(QStringLiteral("MODDIR=/data/adb/modules/rezygisk")));
        const qsizetype defined = lines.indexOf(QStringLiteral("reset_module_prop() {"));
        const qsizetype setup = lines.indexOf(
            QStringLiteral("  sh /data/adb/modules/playintegrityfix/post-fs-data.sh >/dev/null 2>&1"));
        const qsizetype called = lines.indexOf(QStringLiteral(
            "reset_module_prop /system/etc/remora-spoof/rez-mod/module.prop \"$MODDIR\""));
        QVERIFY(defined >= 0 && setup >= 0 && called >= 0);
        QVERIFY(setup < defined && defined < called);
        QCOMPARE(lines.count(QStringLiteral(
                     "reset_module_prop /system/etc/remora-spoof/rez-mod/module.prop \"$MODDIR\"")),
                 1);
        QCOMPARE(lines.value(called + 1),
                 QStringLiteral("cd \"$MODDIR\" && setsid ./bin/zygisk-ptrace64 monitor >/dev/null 2>&1 "
                                "</dev/null &"));
        QCOMPARE(lines.value(called + 2), QStringLiteral("exit 0"));
        // and its check for a running tracer comes before the wipe of $TMP_PATH (bd remora-4mba):
        // Remora's deploy runs this same file, and a second start must not delete the first one's
        // control socket
        const qsizetype check =
            lines.indexOf(QStringLiteral("  [ \"$(cat \"$p/comm\" 2>/dev/null)\" = \"zygisk-ptrace64\" ] && exit 0"));
        const qsizetype wipe = lines.indexOf(
            QStringLiteral("rm -rf \"$TMP_PATH\"; mkdir -p \"$TMP_PATH\"; chmod 555 \"$TMP_PATH\""));
        QVERIFY(check >= 0 && wipe > check);
    }

    // ReZygisk's own post-fs-data.sh, which Magisk runs once Remora's hook or deploy has started the
    // tracer, leaves a running tracer alone (bd remora-4mba): it wiped $TMP_PATH under it, deleting
    // the tracer's control socket, so the status never reached module.prop. The check runs here
    // under /bin/sh with the script's own `set -e`: it must let the script go on when no tracer is
    // running, and stop it when one is, which a process named zygisk-ptrace64 stands in for.
    void rezygiskModuleScriptLeavesARunningTracerAlone() {
        SKIP_ON_WINDOWS("the module script is POSIX sh run by the guest's Magisk");
        const QStringList lines = QString::fromUtf8(readAll(sourcePath(QStringLiteral(
            "vendor/source-build/features/zygisk_pif/rez-mod/post-fs-data.sh")))).split(QLatin1Char('\n'));
        QVERIFY(lines.contains(QStringLiteral("set -e")));
        const qsizetype loop = lines.indexOf(QStringLiteral("for p in /proc/[0-9]*; do"));
        const qsizetype wipe = lines.indexOf(QStringLiteral("rm -rf \"$TMP_PATH\""));
        QVERIFY(loop >= 0 && wipe > loop);
        QCOMPARE(lines.value(loop + 2), QStringLiteral("done"));
        const QString check = lines.mid(loop, 3).join(QLatin1Char('\n'));
        QVERIFY(check.contains(QLatin1String("then exit 0; fi")));

        const auto run = [&check]() {
            QProcess sh;
            sh.start(QStringLiteral("/bin/sh"),
                     {QStringLiteral("-c"), QStringLiteral("set -e\n%1\necho went-on").arg(check)});
            sh.waitForFinished(20000);
            return QString::fromUtf8(sh.readAllStandardOutput()).trimmed();
        };
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString tracer = dir.filePath(QStringLiteral("zygisk-ptrace64"));
        QVERIFY(QFile::copy(QStringLiteral("/bin/sleep"), tracer));
        QVERIFY(QFile::setPermissions(tracer, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        // what the loop itself reads: whether any process here is named zygisk-ptrace64
        const auto tracerRuns = [] {
            for (const QString &pid : QDir(QStringLiteral("/proc")).entryList(QDir::Dirs))
                if (readAll(QStringLiteral("/proc/%1/comm").arg(pid)).trimmed() == "zygisk-ptrace64")
                    return true;
            return false;
        };
        // a test device on this host runs a real one, so only then is the first half not asked
        if (!tracerRuns()) QCOMPARE(run(), QStringLiteral("went-on"));
        // A tracer is found by its /proc/<pid>/comm, the guest's Linux procfs; FreeBSD has none.
        if (!QFile::exists(QStringLiteral("/proc/self/comm"))) QSKIP("no /proc/<pid>/comm");
        QProcess fake;
        fake.start(tracer, {QStringLiteral("30")});
        QVERIFY(fake.waitForStarted(5000));
        QTRY_VERIFY_WITH_TIMEOUT(tracerRuns(), 5000);
        QCOMPARE(run(), QString());
        fake.kill();
        fake.waitForFinished(5000);
    }

    // Something that is neither a file nor a link at module.prop is not the reset's to remove.
    void rezygiskResetLeavesADirectoryAtModulePropAlone() {
        SKIP_ON_WINDOWS("the boot script is POSIX sh run by the guest's init");
        RezygiskFixture f;
        QVERIFY(f.setUp());
        QVERIFY(QFile::remove(f.prop()));
        QVERIFY(QDir().mkpath(f.prop()));
        QVERIFY(writeFile(f.prop() + QStringLiteral("/sentinel"), "keep me\n"));
        QVERIFY(QFile::setPermissions(f.prop() + QStringLiteral("/sentinel"), kMode0600));

        QCOMPARE(f.reset(), QString());
        QVERIFY(QFileInfo(f.prop()).isDir());
        QVERIFY(!QFileInfo(f.prop()).isSymLink());
        QCOMPARE(QDir(f.prop()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden),
                 QStringList{QStringLiteral("sentinel")});
        QCOMPARE(readAll(f.prop() + QStringLiteral("/sentinel")), QByteArray("keep me\n"));
        QCOMPARE(modeOf(f.prop() + QStringLiteral("/sentinel")), kMode0600);
        QCOMPARE(f.leftovers(), QStringList());
    }

    // A replacement that fails leaves a link at module.prop as it was, and what it points at.
    void rezygiskFailedReplacementLeavesTheLinkAlone() {
        SKIP_ON_WINDOWS("the boot script is POSIX sh run by the guest's init");
        RezygiskFixture f;
        QVERIFY(f.setUp());
        const QString victim = f.root() + QStringLiteral("/elsewhere");
        QVERIFY(writeFile(victim, "untouched\n"));
        QVERIFY(QFile::setPermissions(victim, kMode0600));
        QVERIFY(QFile::remove(f.prop()));
        QVERIFY(QFile::link(victim, f.prop()));

        QCOMPARE(f.reset("mv() { return 1; }\n"), QString());
        QVERIFY(QFileInfo(f.prop()).isSymLink());
        QCOMPARE(QFileInfo(f.prop()).symLinkTarget(), victim);
        QCOMPARE(readAll(victim), QByteArray("untouched\n"));
        QCOMPARE(modeOf(victim), kMode0600);
        QCOMPARE(f.leftovers(), QStringList());  // only the staged copy is cleaned up
    }

    // A copy that fails, or comes out short while reporting success, never replaces the last good
    // module.prop, not even in part.
    void rezygiskFailedCopyKeepsTheLastGoodModuleProp_data() {
        QTest::addColumn<QByteArray>("cat");
        QTest::newRow("read fails part way")
            << QByteArray("cat() { head -c 20 \"$1\"; return 1; }\n");
        QTest::newRow("short copy reported as done")
            << QByteArray("cat() { head -c 20 \"$1\"; }\n");
    }
    void rezygiskFailedCopyKeepsTheLastGoodModuleProp() {
        SKIP_ON_WINDOWS("the boot script is POSIX sh run by the guest's init");
        QFETCH(QByteArray, cat);
        RezygiskFixture f;
        QVERIFY(f.setUp());
        QByteArray lastGood = f.clean;
        lastGood.replace("description=", "description=[monitor started] ");
        QVERIFY(writeFile(f.prop(), lastGood));
        QVERIFY(QFile::setPermissions(f.prop(), kMode0644));

        QCOMPARE(f.reset(cat), QString());
        QVERIFY(QFileInfo(f.prop()).isFile());
        QVERIFY(!QFileInfo(f.prop()).isSymLink());
        QCOMPARE(readAll(f.prop()), lastGood);
        QCOMPARE(modeOf(f.prop()), kMode0644);
        QCOMPARE(readAll(f.baked()), f.clean);
        QCOMPARE(f.leftovers(), QStringList());
    }

    void nonLinuxBareIsOneLinuxRefusal_data() {
        QTest::addColumn<bool>("windows");
        QTest::addColumn<bool>("adbPresent");
        QTest::newRow("Windows with adb") << true << true;
        QTest::newRow("Windows without adb") << true << false;
        QTest::newRow("FreeBSD with adb") << false << true;
        QTest::newRow("FreeBSD without adb") << false << false;
    }

    void nonLinuxBareIsOneLinuxRefusal() {
        QFETCH(bool, windows);
        QFETCH(bool, adbPresent);
        HostCapabilities c = withTools();
        c.localOs = windows ? LocalOs::Windows : LocalOs::FreeBSD;
        c.adbPresent = adbPresent;
        c.hostLan = LanInterface{QStringLiteral("eno1"), QStringLiteral("192.168.0.0/24"),
                                 QStringLiteral("192.168.0.1")};
        c.hostRenderNode = QStringLiteral("/dev/dri/renderD128");
        c.hostRenderDriver = QStringLiteral("i915");
        const auto r = checkReadiness(Backend::Bare, c, true, true, true, true);
        QVERIFY(!isReady(r));
        QStringList keys;
        for (const auto &row : r) keys << row.key;
        QCOMPARE(keys, (QStringList{"adb", "bare_linux"}));
        QCOMPARE(r.at(1).remedy, bareNeedsLinuxMessage());
        QStringList blockerKeys;
        for (const auto &row : blockers(r)) blockerKeys << row.key;
        const QStringList expectedBlockers = adbPresent ? QStringList{"bare_linux"}
                                                        : QStringList{"adb", "bare_linux"};
        QCOMPARE(blockerKeys, expectedBlockers);
        c.adbPresent = true;
        c.sshReachable = true;
        c.remoteDockerOk = true;
        QVERIFY(isReady(checkReadiness(Backend::Remote, c)));
        c.adbPresent = false;
        const QString adbPackage = windows ? QStringLiteral("Platform-Tools")
                                           : QStringLiteral("android-tools");
        QVERIFY(checkReadiness(Backend::Remote, c).at(0).remedy.contains(adbPackage));
        const HostCapabilities onLinux = linuxClient();
        QStringList linuxKeys;
        for (const auto &row : checkReadiness(Backend::Bare, onLinux, false, false, false, true))
            linuxKeys << row.key;
        QCOMPARE(linuxKeys, (QStringList{"adb", "docker_group", "docker_daemon", "ashmem"}));
    }

    // `remora check`, doctor and the workspace print the rows in the order checkReadiness returns
    // them, so that order is the contract people read. Every option is on here, so a row that
    // moves, goes missing or changes target fails; whether a row passes does not matter.
    void readinessRowOrderIsPinned() {
        HostCapabilities c = linuxClient();
        c.hostRenderNode = QStringLiteral("/dev/dri/renderD128");
        c.hostRenderDriver = QStringLiteral("i915");
        c.nvidiaVersions.kernel = QStringLiteral("610.57.04");
        c.nvidiaVersions.userspace = QStringList{QStringLiteral("610.57.04")};
        c.dockerImageStore =
            DockerImageStore{DockerImageStoreKind::GraphDriver, QStringLiteral("overlay2")};
        const auto keysOf = [](const QVector<PrereqResult> &rows) {
            QStringList keys;
            for (const PrereqResult &row : rows) keys << row.key;
            return keys;
        };
        const auto everyOption = [&](Backend target, const QStringList &roOverrides) {
            return keysOf(checkReadiness(target, c, /*gpuHost=*/true, /*macvlan=*/true,
                                         /*sharedInputs=*/true, /*needsAshmem=*/true,
                                         {QStringLiteral("host_encode=true")}, roOverrides));
        };

        QCOMPARE(everyOption(Backend::Bare, {}),
                 (QStringList{"adb", "docker_group", "docker_daemon", "docker_image_store",
                              "ashmem", "host_lan", "python3", "host_render_node", "va_driver",
                              "venus_nvidia_node", "nvidia_abi_match", "venus_server",
                              "host_encoder_built", "host_encode_ffmpeg", "host_encode_capture",
                              "venus_guest_libs"}));
        QCOMPARE(everyOption(Backend::Remote, {}),
                 (QStringList{"adb", "ssh_remote", "remote_docker", "docker_image_store",
                              "bare_only_gpu", "host_lan", "python3", "host_render_node",
                              "va_driver"}));

        // A malformed ro_overrides entry adds its row directly after adb, on both targets.
        const QStringList malformed{QStringLiteral("secure")};
        QCOMPARE(everyOption(Backend::Bare, malformed),
                 (QStringList{"adb", "ro_overrides", "docker_group", "docker_daemon",
                              "docker_image_store", "ashmem", "host_lan", "python3",
                              "host_render_node", "va_driver", "venus_nvidia_node",
                              "nvidia_abi_match", "venus_server", "host_encoder_built",
                              "host_encode_ffmpeg", "host_encode_capture", "venus_guest_libs"}));
        QCOMPARE(everyOption(Backend::Remote, malformed),
                 (QStringList{"adb", "ro_overrides", "ssh_remote", "remote_docker",
                              "docker_image_store", "bare_only_gpu", "host_lan", "python3",
                              "host_render_node", "va_driver"}));

        // Remote with nothing probed and every option off.
        QCOMPARE(keysOf(checkReadiness(Backend::Remote, linuxClient(), /*gpuHost=*/false,
                                       /*macvlan=*/false, /*sharedInputs=*/false,
                                       /*needsAshmem=*/false)),
                 (QStringList{"adb", "ssh_remote", "remote_docker"}));
    }

    // A daemon that cannot be asked blocks a bare deploy, and names itself.
    void dockerDaemonDownBlocksBare() {
        HostCapabilities c = linuxClient();
        c.inDockerGroup = true;
        c.modAshmem = true;
        c.dockerDaemonOk = false;
        const auto r = checkReadiness(Backend::Bare, c);
        QVERIFY(!isReady(r));
        bool named = false;
        for (const auto &b : blockers(r))
            if (b.key == QLatin1String("docker_daemon")) named = true;
        QVERIFY(named);
        c.dockerDaemonOk = true;
        QVERIFY(isReady(checkReadiness(Backend::Bare, c)));
    }

    void dockerImageStoreParse() {
        const DockerImageStore ctr = parseDockerImageStore(QStringLiteral(
            R"({"Driver":"overlayfs","DriverStatus":[["driver-type","io.containerd.snapshotter.v1"]]})"));
        QCOMPARE(ctr.kind, DockerImageStoreKind::ContainerdSnapshotter);
        QCOMPARE(ctr.driver, QStringLiteral("overlayfs"));
        const DockerImageStore o2 = parseDockerImageStore(QStringLiteral(
            R"({"Driver":"overlay2","DriverStatus":[["Backing Filesystem","extfs"],["Supports d_type","true"]]})"));
        QCOMPARE(o2.kind, DockerImageStoreKind::GraphDriver);
        QCOMPARE(o2.driver, QStringLiteral("overlay2"));
        QCOMPARE(parseDockerImageStore(QStringLiteral(R"({"Driver":"overlay2"})")).kind,
                 DockerImageStoreKind::GraphDriver);
        QCOMPARE(parseDockerImageStore(QStringLiteral(R"({"Driver":"overlay2","DriverStatus":null})"))
                     .kind,
                 DockerImageStoreKind::GraphDriver);

        const DockerImageStore emptyStatus = parseDockerImageStore(QStringLiteral(
            R"({"Driver":"overlay2","DriverStatus":[]})"));
        QCOMPARE(emptyStatus.kind, DockerImageStoreKind::GraphDriver);
        QCOMPARE(emptyStatus.driver, QStringLiteral("overlay2"));

        const DockerImageStore partialKey = parseDockerImageStore(QStringLiteral(
            R"({"Driver":"overlay2","DriverStatus":[["Pool driver-type","io.containerd.snapshotter.v1"]]})"));
        QCOMPARE(partialKey.kind, DockerImageStoreKind::GraphDriver);
        QCOMPARE(partialKey.driver, QStringLiteral("overlay2"));
    }

    // docker info --format '{{json .}}' ends its stdout in a newline (CRLF through some shells),
    // and the probe hands that stdout over as it is: the line ending must not cost the store.
    // A second object after it is still not one reply.
    void dockerImageStoreParsesTheRealTrailingNewline() {
        const QString ctrReply = QStringLiteral(
            R"({"Driver":"overlayfs","DriverStatus":[["driver-type","io.containerd.snapshotter.v1"]]})");
        const QString o2Reply = QStringLiteral(
            R"({"Driver":"overlay2","DriverStatus":[["Backing Filesystem","extfs"],["Supports d_type","true"]]})");
        for (const QString &ending : {QStringLiteral("\n"), QStringLiteral("\r\n")}) {
            const DockerImageStore ctr = parseDockerImageStore(ctrReply + ending);
            QCOMPARE(ctr.kind, DockerImageStoreKind::ContainerdSnapshotter);
            QCOMPARE(ctr.driver, QStringLiteral("overlayfs"));
            const DockerImageStore o2 = parseDockerImageStore(o2Reply + ending);
            QCOMPARE(o2.kind, DockerImageStoreKind::GraphDriver);
            QCOMPARE(o2.driver, QStringLiteral("overlay2"));
            const DockerImageStore twice = parseDockerImageStore(o2Reply + ending + o2Reply);
            QCOMPARE(twice.kind, DockerImageStoreKind::Unknown);
            QVERIFY(twice.driver.isEmpty());
        }
    }

    // The row sits after the daemon row, is always ok at "info" severity with no remedy, and is
    // absent when nobody asked.
    void dockerImageStoreRowIsInformational() {
        for (const Backend target : {Backend::Bare, Backend::Remote}) {
            HostCapabilities c = linuxClient();
            c.inDockerGroup = true;
            c.dockerDaemonOk = true;
            c.sshReachable = true;
            c.remoteDockerOk = true;
            const auto plain = checkReadiness(target, c);
            for (const auto &r : plain) QVERIFY(r.key != QLatin1String("docker_image_store"));
            const QString daemonKey = target == Backend::Bare ? QStringLiteral("docker_daemon")
                                                              : QStringLiteral("remote_docker");
            const QList<QPair<DockerImageStore, QString>> cases{
                {{DockerImageStoreKind::ContainerdSnapshotter, QStringLiteral("overlayfs")},
                 QStringLiteral("Docker image store: containerd snapshotter (overlayfs)")},
                {{DockerImageStoreKind::GraphDriver, QStringLiteral("overlay2")},
                 QStringLiteral("Docker image store: overlay2 graph driver")},
                {{}, QStringLiteral("Docker image store: not reported by docker info")}};
            for (const auto &[store, label] : cases) {
                c.dockerImageStore = store;
                const auto rows = checkReadiness(target, c);
                QCOMPARE(rows.size(), plain.size() + 1);
                int at = -1;
                for (int i = 0; i < rows.size(); ++i)
                    if (rows.at(i).key == QLatin1String("docker_image_store")) at = i;
                QVERIFY(at > 0);
                QCOMPARE(rows.at(at - 1).key, daemonKey);
                QCOMPARE(rows.at(at).label, label);
                QVERIFY(rows.at(at).ok);
                QVERIFY(rows.at(at).remedy.isEmpty());
                QCOMPARE(rows.at(at).severity, QStringLiteral("info"));
                QCOMPARE(isReady(rows), isReady(plain));
            }
        }
    }

    void dockerImageStoreMalformedStaysUnknown_data() {
        QTest::addColumn<QString>("reply");
        const QJsonValue absent(QJsonValue::Undefined);
        const auto reply = [](const QJsonValue &driver, const QJsonValue &status) {
            QJsonObject o;
            if (!driver.isUndefined()) o.insert(QStringLiteral("Driver"), driver);
            if (!status.isUndefined()) o.insert(QStringLiteral("DriverStatus"), status);
            return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
        };
        const auto marker = [](const QString &v) {
            return QJsonValue(QJsonArray{QJsonArray{QStringLiteral("driver-type"), v}});
        };
        const QString v1 = QStringLiteral("io.containerd.snapshotter.v1");
        const QJsonValue good = marker(v1);
        const QJsonValue ovl(QStringLiteral("overlayfs"));
        QTest::newRow("not-json") << QStringLiteral("Cannot connect to the Docker daemon");
        QTest::newRow("empty") << QString();
        QTest::newRow("json-array") << QStringLiteral("[]");
        QTest::newRow("status-object") << reply(ovl, QJsonObject{{"driver-type", v1}});
        QTest::newRow("status-string") << reply(ovl, v1);
        QTest::newRow("entry-not-array") << reply(ovl, QJsonArray{v1});
        QTest::newRow("entry-one-element")
            << reply(ovl, QJsonArray{QJsonArray{QStringLiteral("driver-type")}});
        QTest::newRow("entry-three-elements")
            << reply(ovl, QJsonArray{QJsonArray{QStringLiteral("driver-type"), v1, v1}});
        QTest::newRow("entry-non-string-value")
            << reply(ovl, QJsonArray{QJsonArray{QStringLiteral("driver-type"), 1}});
        QTest::newRow("conflicting-driver-types")
            << reply(ovl, QJsonArray{QJsonArray{QStringLiteral("driver-type"), v1},
                                     QJsonArray{QStringLiteral("driver-type"),
                                                QStringLiteral("io.containerd.snapshotter.v2")}});
        QTest::newRow("repeated-driver-type")
            << reply(ovl, QJsonArray{QJsonArray{QStringLiteral("driver-type"), v1},
                                     QJsonArray{QStringLiteral("driver-type"), v1}});
        QTest::newRow("other-version") << reply(ovl, marker(QStringLiteral("io.containerd.snapshotter.v2")));
        QTest::newRow("other-namespace") << reply(ovl, marker(QStringLiteral("io.containerd.content.v1")));
        QTest::newRow("bare-prefix-dot") << reply(ovl, marker(QStringLiteral("io.containerd.snapshotter.")));
        QTest::newRow("bare-prefix") << reply(ovl, marker(QStringLiteral("io.containerd.snapshotter")));
        QTest::newRow("bare-prefix-v") << reply(ovl, marker(QStringLiteral("io.containerd.snapshotter.v")));
        QTest::newRow("marker-attached-text") << reply(ovl, marker(v1 + QStringLiteral("extra")));
        QTest::newRow("marker-attached-digit") << reply(ovl, marker(v1 + QStringLiteral("0")));
        QTest::newRow("marker-attached-dot") << reply(ovl, marker(v1 + QStringLiteral(".1")));
        QTest::newRow("marker-trailing-lf") << reply(ovl, marker(v1 + QLatin1Char('\n')));
        QTest::newRow("marker-trailing-crlf") << reply(ovl, marker(v1 + QStringLiteral("\r\n")));
        QTest::newRow("marker-trailing-space") << reply(ovl, marker(v1 + QLatin1Char(' ')));
        QTest::newRow("marker-trailing-text") << reply(ovl, marker(v1 + QStringLiteral(" extra")));
        QTest::newRow("marker-second-line") << reply(ovl, marker(v1 + QStringLiteral("\nextra")));
        QTest::newRow("marker-leading-lf") << reply(ovl, marker(QLatin1Char('\n') + v1));
        QTest::newRow("marker-leading-space") << reply(ovl, marker(QLatin1Char(' ') + v1));
        QTest::newRow("marker-uppercase") << reply(ovl, marker(v1.toUpper()));
        QTest::newRow("driver-missing") << reply(absent, good);
        QTest::newRow("driver-null") << reply(QJsonValue(), good);
        QTest::newRow("driver-number") << reply(2, good);
        QTest::newRow("driver-empty") << reply(QString(), good);
        QTest::newRow("driver-blank") << reply(QStringLiteral("  "), absent);
        QTest::newRow("driver-missing-classic") << reply(absent, absent);
        const QList<QPair<const char *, QString>> badDrivers{
            {"driver-leading-space", QStringLiteral(" overlay2")},
            {"driver-trailing-lf", QStringLiteral("overlay2\n")},
            {"driver-embedded-lf", QStringLiteral("over\nlay2")},
            {"driver-embedded-space", QStringLiteral("over lay2")},
            {"driver-tab", QStringLiteral("overlay2\t")},
            {"driver-esc", QStringLiteral("overlay2") + QChar(0x1b)},
            {"driver-nul", QStringLiteral("overlay2") + QChar(0x00)},
            {"driver-del", QStringLiteral("overlay2") + QChar(0x7f)},
            {"driver-c1", QStringLiteral("overlay2") + QChar(0x85)},
            {"driver-line-separator", QStringLiteral("overlay2") + QChar(0x2028)},
            {"driver-paragraph-separator", QStringLiteral("overlay2") + QChar(0x2029)},
            {"driver-no-break-space", QStringLiteral("overlay") + QChar(0xa0) + QLatin1Char('2')}};
        for (const auto &[name, driver] : badDrivers) {
            QTest::newRow(name) << reply(driver, absent);
            QTest::newRow(qPrintable(QStringLiteral("%1-with-marker").arg(QLatin1String(name))))
                << reply(driver, good);
        }
    }

    // Every reply that is not exactly one of the two recognised shapes reads "not reported" — one
    // informational row for a daemon that was asked, with readiness and blockers unchanged.
    void dockerImageStoreMalformedStaysUnknown() {
        QFETCH(QString, reply);
        const DockerImageStore store = parseDockerImageStore(reply);
        QCOMPARE(store.kind, DockerImageStoreKind::Unknown);
        QVERIFY(store.driver.isEmpty());
        for (const Backend target : {Backend::Bare, Backend::Remote}) {
            HostCapabilities c = linuxClient();
            c.inDockerGroup = true;
            c.dockerDaemonOk = true;
            c.sshReachable = true;
            c.remoteDockerOk = true;
            const auto before = checkReadiness(target, c);
            c.dockerImageStore = store;
            const auto rows = checkReadiness(target, c);
            QCOMPARE(rows.size(), before.size() + 1);
            int found = 0;
            for (const auto &r : rows) {
                if (r.key != QLatin1String("docker_image_store")) continue;
                ++found;
                QCOMPARE(r.label, QStringLiteral("Docker image store: not reported by docker info"));
                QVERIFY(r.ok);
                QVERIFY(r.remedy.isEmpty());
                QCOMPARE(r.severity, QStringLiteral("info"));
            }
            QCOMPARE(found, 1);
            QCOMPARE(isReady(rows), isReady(before));
            QCOMPARE(blockers(rows).size(), blockers(before).size());
        }
    }
    // bd remora-oky7. The ashmem row belongs to the release, not the target: an Android 17 image
    // runs on memfd, so a bare host without the module is READY for it, and the row is not shown
    // at all — while an Android 16 profile on the same host is blocked on it, by name.
    void ashmemRowOnlyForReleasesThatNeedIt() {
        QVERIFY(releaseNeedsAshmem(16));
        QVERIFY(releaseNeedsAshmem(13));
        QVERIFY(!releaseNeedsAshmem(17));
        HostCapabilities c = linuxClient();
        c.inDockerGroup = true;
        c.dockerDaemonOk = true;
        c.modAshmem = false;
        const auto a17 = checkReadiness(Backend::Bare, c, false, false, false,
                                        /*needsAshmem=*/releaseNeedsAshmem(17));
        QVERIFY(isReady(a17));
        for (const PrereqResult &r : a17) QVERIFY(r.key != QLatin1String("ashmem"));
        const auto a16 = checkReadiness(Backend::Bare, c, false, false, false,
                                        /*needsAshmem=*/releaseNeedsAshmem(16));
        QVERIFY(!isReady(a16));
        QCOMPARE(blockers(a16).size(), 1);
        QCOMPARE(blockers(a16).first().key, QStringLiteral("ashmem"));
    }
    // bd remora-u898. A profile that never names its release still asks for the module: this goes
    // through the resolver's own default rather than a literal, so a change to that default or to
    // releaseNeedsAshmem that drops the row for every such profile fails here. A release after 17
    // runs on memfd like 17 does.
    void unsetReleaseStillAsksForAshmem() {
        const int unset = resolve(RemoraConfig{}, Backend::Bare).androidVersion;
        QVERIFY(releaseNeedsAshmem(unset));
        QVERIFY(!releaseNeedsAshmem(18));
        HostCapabilities c = linuxClient();
        c.inDockerGroup = true;
        c.dockerDaemonOk = true;
        c.modAshmem = false;
        const auto rows = checkReadiness(Backend::Bare, c, false, false, false,
                                         /*needsAshmem=*/releaseNeedsAshmem(unset));
        int found = 0;
        for (const PrereqResult &r : rows) {
            if (r.key != QLatin1String("ashmem")) continue;
            ++found;
            QVERIFY(!r.ok);
        }
        QCOMPARE(found, 1);
        QVERIFY(!isReady(rows));
        bool blocking = false;
        for (const PrereqResult &r : blockers(rows))
            if (r.key == QLatin1String("ashmem")) blocking = true;
        QVERIFY(blocking);
    }
    // bd remora-4ei.36. The bridge script's interpreter, asked only of a profile that shares
    // devices (the macvlan pattern), and never a blocker — the deploy step is advisory, so the
    // check must not block harder than the deploy does. Without this row, a docker host missing
    // python3 fails every expose with "could not run remora-input-share.py" and nothing names why.
    void python3RowAppearsOnlyWhenSharingInputs() {
        HostCapabilities c = linuxClient();
        c.inDockerGroup = true;
        c.dockerDaemonOk = true;
        c.modAshmem = true;
        // Not sharing: no row, however the host looks.
        QVERIFY(rowByKey(checkReadiness(Backend::Bare, c), QStringLiteral("python3")).key.isEmpty());
        // Sharing, python3 missing: named with the remedy, and still READY.
        const QVector<PrereqResult> missing = checkReadiness(
            Backend::Bare, c, /*gpuHost=*/false, /*macvlan=*/false, /*sharedInputs=*/true);
        const PrereqResult bad = rowByKey(missing, QStringLiteral("python3"));
        QVERIFY(!bad.ok);
        QCOMPARE(bad.severity, QStringLiteral("optional"));
        QVERIFY(bad.remedy.contains(QStringLiteral("remora-input-share.py")));
        QVERIFY(isReady(missing));
        // Sharing, python3 present: ok.
        c.python3Present = true;
        QVERIFY(rowByKey(checkReadiness(Backend::Bare, c, false, false, true),
                         QStringLiteral("python3"))
                    .ok);
    }
    // The row is asked of the resolved config, not the backend: a remote profile that shares
    // devices runs the bridge on the remote docker host, so it needs the same row there.
    void python3RowIsOptionalOnRemoteToo() {
        HostCapabilities c = linuxClient();
        c.sshReachable = true;
        c.remoteDockerOk = true;
        c.python3Present = false;
        const auto rows = [](const QVector<PrereqResult> &v) {
            QVector<PrereqResult> out;
            for (const PrereqResult &r : v)
                if (r.key == QLatin1String("python3")) out << r;
            return out;
        };
        const QVector<PrereqResult> missing = checkReadiness(
            Backend::Remote, c, /*gpuHost=*/false, /*macvlan=*/false, /*sharedInputs=*/true);
        const QVector<PrereqResult> bad = rows(missing);
        QCOMPARE(bad.size(), 1);
        QCOMPARE(bad.first().label,
                 QStringLiteral("python3 on the docker host (runs the shared_inputs bridge)"));
        QVERIFY(!bad.first().ok);
        QCOMPARE(bad.first().severity, QStringLiteral("optional"));
        QVERIFY(bad.first().remedy.contains(QStringLiteral("remora-input-share.py")));
        QVERIFY(isReady(missing));
        QVERIFY(blockers(missing).isEmpty());
        c.python3Present = true;
        const QVector<PrereqResult> good = rows(checkReadiness(Backend::Remote, c, false, false, true));
        QCOMPARE(good.size(), 1);
        QVERIFY(good.first().ok);
        QVERIFY(rows(checkReadiness(Backend::Remote, c, false, false, false)).isEmpty());
    }

    // bd remora-kcjd. macvlan's parent/subnet/gateway are read off the docker host, never typed,
    // so the row is asked only of a macvlan profile, blocks when nothing was read, and when
    // something was it names all three: a macvlan on the wrong parent is reachable from nowhere.
    void hostLanRowIsRequiredAndNamesWhatWasRead() {
        HostCapabilities c = linuxClient();
        c.inDockerGroup = true;
        c.dockerDaemonOk = true;
        c.modAshmem = true;
        // No macvlan: no row, and the fixture is otherwise ready.
        const QVector<PrereqResult> bridge =
            checkReadiness(Backend::Bare, c, /*gpuHost=*/false, /*macvlan=*/false);
        QVERIFY(rowByKey(bridge, QStringLiteral("host_lan")).key.isEmpty());
        QVERIFY(isReady(bridge));
        // macvlan, nothing read: a required row, and the only blocker.
        const QVector<PrereqResult> unread =
            checkReadiness(Backend::Bare, c, /*gpuHost=*/false, /*macvlan=*/true);
        const PrereqResult missing = rowByKey(unread, QStringLiteral("host_lan"));
        QCOMPARE(missing.key, QStringLiteral("host_lan"));
        QVERIFY(!missing.ok);
        QCOMPARE(missing.severity, QStringLiteral("required"));
        QVERIFY(!isReady(unread));
        QCOMPARE(blockers(unread).size(), 1);
        QCOMPARE(blockers(unread).first().key, QStringLiteral("host_lan"));
        // macvlan, read: ok, and the label carries every value that was read.
        c.hostLan = LanInterface{QStringLiteral("eno1"), QStringLiteral("192.168.0.0/24"),
                                 QStringLiteral("192.168.0.1")};
        const QVector<PrereqResult> read =
            checkReadiness(Backend::Bare, c, /*gpuHost=*/false, /*macvlan=*/true);
        const PrereqResult ok = rowByKey(read, QStringLiteral("host_lan"));
        QVERIFY(ok.ok);
        QCOMPARE(ok.severity, QStringLiteral("required"));
        QVERIFY(ok.label.contains(QLatin1String("eno1")));
        QVERIFY(ok.label.contains(QLatin1String("192.168.0.0/24")));
        QVERIFY(ok.label.contains(QLatin1String("192.168.0.1")));
        QVERIFY(isReady(read));
    }

    // bd remora-81cp. Every other GPU row stayed green through the real failure — a driver update
    // without a reboot breaks nothing that is INSTALLED, only what is LOADED — so this row is the
    // one that names it. Reported only when both sides are known: absence of either is the
    // venus_nvidia_node row's business, and a non-NVIDIA host must not grow a row about NVIDIA.
    void nvidiaAbiMismatchIsNamedButNeverBlocks() {
        HostCapabilities c = linuxClient();
        c.inDockerGroup = true;
        c.dockerDaemonOk = true;
        c.modAshmem = true;
        // No NVIDIA at all: no row.
        QVERIFY(rowByKey(checkReadiness(Backend::Bare, c, /*gpuHost=*/true),
                         QStringLiteral("nvidia_abi_match"))
                    .key.isEmpty());
        // Mismatch: the row fails, carries BOTH versions and the reboot remedy — and stays a
        // "gpu" line, because a deploy that never wanted Venus is not broken by a stale module.
        c.nvidiaVersions.kernel = QStringLiteral("610.43.03");
        c.nvidiaVersions.userspace = QStringList{QStringLiteral("610.57.04")};
        const PrereqResult bad = rowByKey(checkReadiness(Backend::Bare, c, /*gpuHost=*/true),
                                          QStringLiteral("nvidia_abi_match"));
        QVERIFY(!bad.ok);
        QCOMPARE(bad.severity, QStringLiteral("gpu"));
        QVERIFY(bad.remedy.contains(QStringLiteral("610.43.03")));
        QVERIFY(bad.remedy.contains(QStringLiteral("610.57.04")));
        QVERIFY(bad.remedy.contains(QStringLiteral("Reboot")));
        QVERIFY(isReady(checkReadiness(Backend::Bare, c, /*gpuHost=*/true)));
        // Matched: ok, and the label names the version so the check output states what is loaded.
        c.nvidiaVersions.kernel = QStringLiteral("610.57.04");
        const PrereqResult good = rowByKey(checkReadiness(Backend::Bare, c, /*gpuHost=*/true),
                                           QStringLiteral("nvidia_abi_match"));
        QVERIFY(good.ok);
        QVERIFY(good.label.contains(QStringLiteral("610.57.04")));
    }

    // bd remora-c19e. Real hosts produce the two half-known states — a module loaded with no
    // userspace library found, or a library installed with no module loaded — and neither is a
    // comparison, so neither may grow a row or change readiness. The two sides use versions that
    // disagree: a guard that let one side through alone would add a row claiming a match nobody
    // checked, and that row fails this test.
    void nvidiaAbiMatchNeedsBothVersions() {
        HostCapabilities c = linuxClient();
        c.inDockerGroup = true;
        c.dockerDaemonOk = true;
        c.modAshmem = true;
        const auto has = [](const QVector<PrereqResult> &v, const QString &key) {
            for (const PrereqResult &r : v)
                if (r.key == key) return true;
            return false;
        };
        const QString abi = QStringLiteral("nvidia_abi_match");
        const QVector<PrereqResult> none = checkReadiness(Backend::Bare, c, /*gpuHost=*/true);
        QVERIFY(!has(none, abi));
        const bool baseline = isReady(none);
        QVERIFY(baseline);

        // Only the kernel side: a loaded module, no userspace library found.
        HostCapabilities kernelOnly = c;
        kernelOnly.nvidiaVersions.kernel = QStringLiteral("610.43.03");
        const QVector<PrereqResult> k = checkReadiness(Backend::Bare, kernelOnly, true);
        QVERIFY(!has(k, abi));
        QCOMPARE(isReady(k), baseline);
        QCOMPARE(k.size(), none.size());

        // An engaged but empty kernel value with no userspace is no pair either.
        HostCapabilities kernelEmpty = c;
        kernelEmpty.nvidiaVersions.kernel = QString();
        const QVector<PrereqResult> ke = checkReadiness(Backend::Bare, kernelEmpty, true);
        QVERIFY(!has(ke, abi));
        QCOMPARE(isReady(ke), baseline);

        // Only the userspace side: libraries installed (one, then several), no module loaded.
        HostCapabilities userOnly = c;
        userOnly.nvidiaVersions.userspace = QStringList{QStringLiteral("610.57.04")};
        const QVector<PrereqResult> u = checkReadiness(Backend::Bare, userOnly, true);
        QVERIFY(!has(u, abi));
        QCOMPARE(isReady(u), baseline);
        QCOMPARE(u.size(), none.size());
        userOnly.nvidiaVersions.userspace << QStringLiteral("610.43.03");
        const QVector<PrereqResult> u2 = checkReadiness(Backend::Bare, userOnly, true);
        QVERIFY(!has(u2, abi));
        QCOMPARE(isReady(u2), baseline);
    }

    // Host encode is reported so it can be DISCOVERED, and never blocks: a machine that does not
    // want it is not broken for lacking it. Before these checks a missing piece surfaced only at
    // connect, as a log line the CLI summarises away.
    void hostEncodeIsReportedButNeverBlocks() {
        HostCapabilities c = linuxClient();
        c.inDockerGroup = true;
        c.dockerDaemonOk = true;
        c.modAshmem = true;
        const QVector<PrereqResult> none = checkReadiness(Backend::Bare, c, /*gpuHost=*/true);
        QCOMPARE(rowByKey(none, QStringLiteral("host_encoder_built")).key,
                 QStringLiteral("host_encoder_built"));
        QVERIFY(!rowByKey(none, QStringLiteral("host_encoder_built")).ok);
        QVERIFY(!rowByKey(none, QStringLiteral("host_encode_ffmpeg")).ok);
        QVERIFY(!rowByKey(none, QStringLiteral("host_encode_capture")).ok);
        // ...and none of them is a blocker.
        QVERIFY(isReady(none));

        c.hostEncoderPath = QStringLiteral("/opt/remora/vendor/native/remora-frame-encoder");
        c.ffmpegHevcVulkan = true;
        c.venusCapturePatched = true;
        const QVector<PrereqResult> all = checkReadiness(Backend::Bare, c, /*gpuHost=*/true);
        QVERIFY(rowByKey(all, QStringLiteral("host_encoder_built")).ok);
        QCOMPARE(rowByKey(all, QStringLiteral("host_encoder_built")).label,
                 QStringLiteral("Host frame encoder built"));
        QVERIFY(rowByKey(all, QStringLiteral("host_encode_ffmpeg")).ok);
        QVERIFY(rowByKey(all, QStringLiteral("host_encode_capture")).ok);
    }

    void blockersKeepOnlyFailedRequiredRows() {
        const auto row = [](const char *key, bool ok, const char *severity) {
            return PrereqResult{QString::fromLatin1(key), QString(), ok, QString(),
                                QString::fromLatin1(severity)};
        };
        // Failing required rows on both sides of passing ones and of failing rows of every other
        // severity, an empty severity and one that only contains "required".
        const QVector<PrereqResult> mixed = {
            row("pass_a", true, "required"),       row("fail_a", false, "required"),
            row("gpu_off", false, "gpu"),          row("opt_off", false, "optional"),
            row("pass_b", true, "required"),       row("info_off", false, "info"),
            row("blank_off", false, ""),           row("near_off", false, "required_soft"),
            row("fail_b", false, "required"),      row("case_off", false, "Required"),
        };
        QVERIFY(!isReady(mixed));
        const QVector<PrereqResult> b = blockers(mixed);
        QCOMPARE(b.size(), 2);
        QCOMPARE(b.at(0).key, QStringLiteral("fail_a"));
        QCOMPARE(b.at(1).key, QStringLiteral("fail_b"));

        // Passing required rows and failing non-required rows only: ready, nothing blocks.
        const QVector<PrereqResult> advisory = {
            row("pass_a", true, "required"), row("gpu_off", false, "gpu"),
            row("opt_off", false, "optional"), row("pass_b", true, "required"),
            row("info_off", false, "info"),
        };
        QVERIFY(isReady(advisory));
        QVERIFY(blockers(advisory).isEmpty());

        // Nothing at all is ready, and a lone failing required row is the whole of the blockers.
        QVERIFY(isReady({}));
        QVERIFY(blockers({}).isEmpty());
        const QVector<PrereqResult> lone = {row("fail_a", false, "required")};
        QVERIFY(!isReady(lone));
        QCOMPARE(blockers(lone).size(), 1);
    }

    void bareReady() {
        HostCapabilities c = linuxClient();
        c.inDockerGroup = true;
        c.dockerDaemonOk = true;
        c.modAshmem = true;
        QVERIFY(isReady(checkReadiness(Backend::Bare, c)));
    }

    void bareMissingAshmem() {
        HostCapabilities c = linuxClient();
        c.inDockerGroup = true;
        c.dockerDaemonOk = true;
        QVERIFY(!isReady(checkReadiness(Backend::Bare, c)));
    }

    // bd remora-4ei.80 — the software-video fallback must be a STATED fact, not a discovery.
    // A probed driver with no VA mapping gets a failing "gpu"-severity row (advisory: it must
    // never block a deploy); a mapped driver passes; no probe, no row.
    void bareUnmappedVaDriverIsNamedNotSilent() {
        HostCapabilities c = linuxClient();
        c.inDockerGroup = true;
        c.dockerDaemonOk = true;
        c.modAshmem = true;
        c.hostRenderNode = QStringLiteral("/dev/dri/renderD128");
        c.hostRenderDriver = QStringLiteral("nouveau");
        const auto rows = checkReadiness(Backend::Bare, c, /*gpuHost=*/true);
        bool found = false;
        for (const PrereqResult &r : rows)
            if (r.key == QLatin1String("va_driver")) {
                found = true;
                QVERIFY(!r.ok);
                QCOMPARE(r.severity, QStringLiteral("gpu"));
                QVERIFY(r.remedy.contains(QLatin1String("nouveau")));
            }
        QVERIFY(found);
        QVERIFY(isReady(rows));  // advisory only — never a blocker
        c.hostRenderDriver = QStringLiteral("amdgpu");
        for (const PrereqResult &r : checkReadiness(Backend::Bare, c, true))
            if (r.key == QLatin1String("va_driver")) QVERIFY(r.ok);
    }

    // bd remora-4ei.79 — host mode names the GPU it will render on, so a SwiftShader fallback
    // cannot pass as success. A node with no readable driver still names the node; no node at all
    // is a failing "gpu" line, never a blocker, since the image's own scan may still find one.
    void hostRenderNodeRowNamesTheProbedGpu() {
        HostCapabilities c = linuxClient();
        c.inDockerGroup = true;
        c.dockerDaemonOk = true;
        c.modAshmem = true;
        // Node and driver probed: ok, and the label carries both.
        c.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        c.hostRenderDriver = QStringLiteral("i915");
        const PrereqResult named = rowByKey(checkReadiness(Backend::Bare, c, /*gpuHost=*/true),
                                            QStringLiteral("host_render_node"));
        QCOMPARE(named.key, QStringLiteral("host_render_node"));
        QVERIFY(named.ok);
        QCOMPARE(named.label, QStringLiteral("Host GPU: /dev/dri/renderD129 (i915)"));
        // Node probed, driver not: still ok, the label says so, and there is no VA judgement to
        // make without a driver.
        c.hostRenderDriver.reset();
        const QVector<PrereqResult> noDriver = checkReadiness(Backend::Bare, c, /*gpuHost=*/true);
        const PrereqResult unknown = rowByKey(noDriver, QStringLiteral("host_render_node"));
        QCOMPARE(unknown.key, QStringLiteral("host_render_node"));
        QVERIFY(unknown.ok);
        QCOMPARE(unknown.label, QStringLiteral("Host GPU: /dev/dri/renderD129 (unknown driver)"));
        QVERIFY(rowByKey(noDriver, QStringLiteral("va_driver")).key.isEmpty());
        // No node: a failing "gpu" line, and the host is still ready.
        c.hostRenderNode.reset();
        const QVector<PrereqResult> noNode = checkReadiness(Backend::Bare, c, /*gpuHost=*/true);
        const PrereqResult missing = rowByKey(noNode, QStringLiteral("host_render_node"));
        QCOMPARE(missing.key, QStringLiteral("host_render_node"));
        QVERIFY(!missing.ok);
        QCOMPARE(missing.severity, QStringLiteral("gpu"));
        QVERIFY(isReady(noNode));
    }

    // The Venus trio, like host encode, is reported so it can be discovered and never blocks: a
    // host without the NVIDIA node, the render server or the guest libraries is still ready, and
    // each row turns ok on its own probed piece.
    void venusRowsAreReportedButNeverBlock() {
        HostCapabilities c = linuxClient();
        c.inDockerGroup = true;
        c.dockerDaemonOk = true;
        c.modAshmem = true;
        const QStringList trio{QStringLiteral("venus_nvidia_node"), QStringLiteral("venus_server"),
                               QStringLiteral("venus_guest_libs")};
        // Nothing probed: every row shown, failing, at "gpu" severity, and the host still ready.
        const QVector<PrereqResult> none = checkReadiness(Backend::Bare, c, /*gpuHost=*/true);
        for (const QString &key : trio) {
            const PrereqResult row = rowByKey(none, key);
            QCOMPARE(row.key, key);
            QVERIFY(!row.ok);
            QCOMPARE(row.severity, QStringLiteral("gpu"));
        }
        QVERIFY(isReady(none));
        // All three probed: every row ok, and still ready.
        c.hostNvidiaRenderNode = QStringLiteral("/dev/dri/renderD129");
        c.venusServerPath = QStringLiteral("/opt/remora/venus/bin/virgl_test_server");
        c.venusLibDir = QStringLiteral("/opt/remora/venus/guest-libs");
        const QVector<PrereqResult> all = checkReadiness(Backend::Bare, c, /*gpuHost=*/true);
        for (const QString &key : trio) {
            const PrereqResult row = rowByKey(all, key);
            QCOMPARE(row.key, key);
            QVERIFY(row.ok);
        }
        QVERIFY(isReady(all));
    }

    void remoteReady() {
        HostCapabilities c = withTools();
        c.sshReachable = true;
        c.remoteDockerOk = true;
        QVERIFY(isReady(checkReadiness(Backend::Remote, c)));
    }

    // bd remora-7oih.3 — what preflight refuses, check reports as a required failure, in the same
    // words; and the Venus/host-encode rows are bare-only, because the remote probe no longer
    // scans for pieces nothing on remote would use.
    void remoteBareOnlyGpuSettingsAreNotReady() {
        HostCapabilities c = withTools();
        c.sshReachable = true;
        c.remoteDockerOk = true;
        const QStringList asked{QStringLiteral("host_encode=true")};
        const QVector<PrereqResult> rows =
            checkReadiness(Backend::Remote, c, /*gpuHost=*/true, false, false, true, asked);
        QVERIFY(!isReady(rows));
        const PrereqResult row = rowByKey(rows, QStringLiteral("bare_only_gpu"));
        QVERIFY(row.label.contains(QStringLiteral("host_encode=true")));
        QCOMPARE(row.remedy, bareOnlyFeaturesRefusal(asked));
        QVERIFY(rowByKey(rows, QStringLiteral("venus_server")).key.isEmpty());
        QVERIFY(rowByKey(rows, QStringLiteral("host_encoder_built")).key.isEmpty());
        QVERIFY(isReady(checkReadiness(Backend::Remote, c, true)));
        // Bare keeps the advisory rows.
        QVERIFY(!rowByKey(checkReadiness(Backend::Bare, linuxClient(), true), QStringLiteral("venus_server"))
                     .key.isEmpty());
    }

    // bd remora-9roj.6 — each ro_overrides entry becomes androidboot.ro.<entry>, and init sets
    // ro.<key> only from "key=value" with a key. Every other shape is refused by name, with the
    // entry as it should have been written.
    void roOverridesRefusalNamesEachMalformedEntry_data() {
        QTest::addColumn<QString>("entry");
        QTest::addColumn<QString>("fix");
        QTest::newRow("no '='") << QStringLiteral("secure") << QStringLiteral("write secure=<value>");
        QTest::newRow("empty key") << QStringLiteral("=1") << QStringLiteral("write <name>=1");
        QTest::newRow("full property name")
            << QStringLiteral("ro.secure=0") << QStringLiteral("write secure=0");
        // The shapes the three combine into: the fix never keeps a ro. prefix or drops a value.
        QTest::newRow("full name, no '='")
            << QStringLiteral("ro.secure") << QStringLiteral("write secure=<value>");
        QTest::newRow("prefix twice")
            << QStringLiteral("ro.ro.secure=0") << QStringLiteral("write secure=0");
        QTest::newRow("prefix alone") << QStringLiteral("ro.=1") << QStringLiteral("write <name>=1");
        QTest::newRow("empty entry") << QString() << QStringLiteral("write <name>=<value>");
        QTest::newRow("bare '='") << QStringLiteral("=") << QStringLiteral("write <name>=");
        // An entry that looks like a placeholder is quoted as written, never substituted into.
        QTest::newRow("percent") << QStringLiteral("%2") << QStringLiteral("write %2=<value>");
    }
    void roOverridesRefusalNamesEachMalformedEntry() {
        QFETCH(QString, entry);
        QFETCH(QString, fix);
        const QString said = roOverridesRefusal({entry});
        QVERIFY2(said.contains(QLatin1Char('\'') + entry + QLatin1Char('\'')), qPrintable(said));
        QVERIFY2(said.contains(fix), qPrintable(said));
        QVERIFY2(said.contains(QStringLiteral("ro_overrides")), qPrintable(said));
        // Alongside good entries it names only the bad one.
        const QString mixed =
            roOverridesRefusal({QStringLiteral("first_api_level=25"), entry, QStringLiteral("a=b")});
        QVERIFY2(mixed.contains(QLatin1Char('\'') + entry + QLatin1Char('\'')), qPrintable(mixed));
        QVERIFY2(!mixed.contains(QStringLiteral("'first_api_level=25'")), qPrintable(mixed));
        QVERIFY2(!mixed.contains(QStringLiteral("'a=b'")), qPrintable(mixed));
    }

    void roOverridesRefusalNamesEveryBadEntryAtOnce() {
        const QString said = roOverridesRefusal(
            {QStringLiteral("secure"), QStringLiteral("=1"), QStringLiteral("ro.secure=0")});
        QVERIFY2(said.contains(QStringLiteral("'secure'")), qPrintable(said));
        QVERIFY2(said.contains(QStringLiteral("'=1'")), qPrintable(said));
        QVERIFY2(said.contains(QStringLiteral("'ro.secure=0'")), qPrintable(said));
        // …and says what the full-name one would have set.
        QVERIFY2(said.contains(QStringLiteral("ro.ro.secure")), qPrintable(said));
    }

    void roOverridesRefusalPassesWellFormedEntries_data() {
        QTest::addColumn<QStringList>("entries");
        QTest::newRow("empty list") << QStringList();
        QTest::newRow("secure=0") << QStringList{QStringLiteral("secure=0")};
        // Only the FIRST '=' splits: the value may hold more.
        QTest::newRow("a=b=c") << QStringList{QStringLiteral("a=b=c")};
        QTest::newRow("dotted name") << QStringList{QStringLiteral("product.first_api_level=25")};
        // Names that contain "ro" without starting with the "ro." prefix are their own names.
        QTest::newRow("rosecure=0") << QStringList{QStringLiteral("rosecure=0")};
        QTest::newRow("ro=1") << QStringList{QStringLiteral("ro=1")};
        QTest::newRow("build.ro.x=1") << QStringList{QStringLiteral("build.ro.x=1")};
        // An empty value is a value: init sets the property to "".
        QTest::newRow("empty value") << QStringList{QStringLiteral("secure=")};
        QTest::newRow("value with ro.") << QStringList{QStringLiteral("x=ro.secure")};
        QTest::newRow("several")
            << QStringList{QStringLiteral("secure=0"), QStringLiteral("debuggable=1")};
    }
    void roOverridesRefusalPassesWellFormedEntries() {
        QFETCH(QStringList, entries);
        QCOMPARE(roOverridesRefusal(entries), QString());
    }

    // What preflight refuses, check reports as a required failure in the same words — on both
    // targets, since it is a profile fact and every target hands the args to the same init.
    void malformedRoOverridesAreNotReadyOnEveryTarget() {
        HostCapabilities bare = linuxClient();
        bare.inDockerGroup = true;
        bare.dockerDaemonOk = true;
        HostCapabilities remote = withTools();
        remote.sshReachable = true;
        remote.remoteDockerOk = true;
        const QStringList bad{QStringLiteral("secure=0"), QStringLiteral("secure")};
        for (const Backend target : {Backend::Bare, Backend::Remote}) {
            const HostCapabilities caps = target == Backend::Bare ? bare : remote;
            const QString name = backendToString(target);
            const auto rows = [&](const QStringList &ro) {
                return checkReadiness(target, caps, false, false, false, /*needsAshmem=*/false, {},
                                      ro);
            };
            QVERIFY2(isReady(rows({})), qPrintable(name));
            const QVector<PrereqResult> refused = rows(bad);
            QVERIFY2(!isReady(refused), qPrintable(name));
            const PrereqResult row = rowByKey(refused, QStringLiteral("ro_overrides"));
            QCOMPARE(row.key, QStringLiteral("ro_overrides"));
            QVERIFY(!row.ok);
            QCOMPARE(row.severity, QStringLiteral("required"));
            QCOMPARE(row.remedy, roOverridesRefusal(bad));
            QCOMPARE(blockers(refused).size(), 1);  // the only thing short is the profile
            QVERIFY(formatPrereqRow(row).contains(QStringLiteral("'secure'")));
            // Good and empty lists add no row at all.
            for (const QStringList &good : {QStringList{}, QStringList{QStringLiteral("secure=0"),
                                                                       QStringLiteral("a=b=c")}}) {
                const QVector<PrereqResult> fine = rows(good);
                QVERIFY2(isReady(fine), qPrintable(name));
                QVERIFY2(rowByKey(fine, QStringLiteral("ro_overrides")).key.isEmpty(), qPrintable(name));
            }
        }
        // A Windows client asked for bare is refused for being Windows; the profile's fault is
        // still named rather than hidden behind that.
        HostCapabilities windows = withTools();
        windows.localOs = LocalOs::Windows;
        const auto onWindows =
            checkReadiness(Backend::Bare, windows, false, false, false, true, {}, bad);
        QVERIFY(!rowByKey(onWindows, QStringLiteral("ro_overrides")).key.isEmpty());
        QVERIFY(!rowByKey(onWindows, QStringLiteral("bare_linux")).key.isEmpty());
    }

    void remoteNoDocker() {
        HostCapabilities c = withTools();
        c.sshReachable = true;
        c.remoteDockerOk = false;
        QVERIFY(!isReady(checkReadiness(Backend::Remote, c)));
    }

    // The host GPU, VA driver and host LAN rows are asked of the resolved config, not the backend:
    // a remote profile renders on the remote host's GPU and creates its macvlan there, so a remote
    // macvlan profile with nothing read must block exactly as a bare one does.
    void remoteHostGpuAndLanRowsAreAskedToo() {
        HostCapabilities c = withTools();
        c.sshReachable = true;
        c.remoteDockerOk = true;
        // Host GPU probed on the remote: the row is ok and names node and driver, and the VA row
        // for that driver is there too.
        c.hostRenderNode = QStringLiteral("/dev/dri/renderD129");
        c.hostRenderDriver = QStringLiteral("i915");
        const QVector<PrereqResult> gpu =
            checkReadiness(Backend::Remote, c, /*gpuHost=*/true, /*macvlan=*/false);
        const PrereqResult node = rowByKey(gpu, QStringLiteral("host_render_node"));
        QCOMPARE(node.key, QStringLiteral("host_render_node"));
        QVERIFY(node.ok);
        QVERIFY(node.label.contains(QLatin1String("/dev/dri/renderD129")));
        QVERIFY(node.label.contains(QLatin1String("i915")));
        const PrereqResult va = rowByKey(gpu, QStringLiteral("va_driver"));
        QCOMPARE(va.key, QStringLiteral("va_driver"));
        QVERIFY(va.ok);
        QVERIFY(isReady(gpu));
        // macvlan, nothing read on the remote: a required row, and the only blocker.
        const QVector<PrereqResult> unread =
            checkReadiness(Backend::Remote, c, /*gpuHost=*/true, /*macvlan=*/true);
        const PrereqResult missing = rowByKey(unread, QStringLiteral("host_lan"));
        QCOMPARE(missing.key, QStringLiteral("host_lan"));
        QVERIFY(!missing.ok);
        QCOMPARE(missing.severity, QStringLiteral("required"));
        QVERIFY(!isReady(unread));
        QCOMPARE(blockers(unread).size(), 1);
        QCOMPARE(blockers(unread).first().key, QStringLiteral("host_lan"));
        // macvlan, read: ok, and the remote profile is ready.
        c.hostLan = LanInterface{QStringLiteral("eno1"), QStringLiteral("192.168.0.0/24"),
                                 QStringLiteral("192.168.0.1")};
        const QVector<PrereqResult> read =
            checkReadiness(Backend::Remote, c, /*gpuHost=*/true, /*macvlan=*/true);
        const PrereqResult lan = rowByKey(read, QStringLiteral("host_lan"));
        QVERIFY(lan.ok);
        QCOMPARE(lan.severity, QStringLiteral("required"));
        QVERIFY(lan.label.contains(QLatin1String("eno1")));
        QVERIFY(isReady(read));
    }

    void adbMissingIsTheSoleRequiredBlocker_data() {
        QTest::addColumn<bool>("remote");
        QTest::newRow("bare") << false;
        QTest::newRow("remote") << true;
    }

    // Both targets require the client's adb. Use a Linux client to pin the package remedy.
    void adbMissingIsTheSoleRequiredBlocker() {
        QFETCH(bool, remote);
        const Backend backend = remote ? Backend::Remote : Backend::Bare;
        const auto find = [](const QVector<PrereqResult> &v, const QString &key) {
            int found = 0;
            PrereqResult row;
            for (const PrereqResult &r : v)
                if (r.key == key) {
                    ++found;
                    row = r;
                }
            return qMakePair(found, row);
        };
        HostCapabilities c = linuxClient();
        if (remote) {
            c.sshReachable = true;
            c.remoteDockerOk = true;
        } else {
            c.inDockerGroup = true;
            c.dockerDaemonOk = true;
            c.modAshmem = true;
        }

        c.adbPresent = false;
        const QVector<PrereqResult> missing = checkReadiness(backend, c);
        const auto [missingCount, bad] = find(missing, QStringLiteral("adb"));
        QCOMPARE(missingCount, 1);
        QCOMPARE(bad.label, QStringLiteral("adb present on the host"));
        QVERIFY(!bad.ok);
        QCOMPARE(bad.severity, QStringLiteral("required"));
        QCOMPARE(bad.remedy, QStringLiteral("install android-tools (provides adb)"));
        QVERIFY(!isReady(missing));
        const QVector<PrereqResult> blocking = blockers(missing);
        QCOMPARE(blocking.size(), 1);
        QCOMPARE(blocking.first().key, QStringLiteral("adb"));
        QCOMPARE(blocking.first().label, bad.label);
        QCOMPARE(blocking.first().remedy, bad.remedy);
        QVERIFY(!blocking.first().ok);
        QCOMPARE(blocking.first().severity, QStringLiteral("required"));

        c.adbPresent = true;
        const QVector<PrereqResult> present = checkReadiness(backend, c);
        const auto [presentCount, good] = find(present, QStringLiteral("adb"));
        QCOMPARE(presentCount, 1);
        QCOMPARE(good.label, QStringLiteral("adb present on the host"));
        QVERIFY(good.ok);
        QCOMPARE(good.severity, QStringLiteral("required"));
        QVERIFY(isReady(present));
        QVERIFY(blockers(present).isEmpty());
    }

    // bd remora-bm7.11. A TARGET_ARCH_VARIANT image SIGILLs on a CPU without the ISA — it does not
    // degrade — and delivering an image between machines is a `docker save | ssh docker load` with
    // no step that would notice. These pin the table against the REAL CPUs involved, because the
    // whole value of this check is being right in both directions: a miss ships a device that will
    // not boot, and a false refusal is the failure mode that got an earlier preflight deleted.
    //
    // The two flag lines below are the MEASURED /proc/cpuinfo sets, trimmed to the
    // tokens this table looks at, not invented.
    static QString zen1Flags() {  // EPYC 7551P / Ryzen 7 2700X — both AMD hosts
        return QStringLiteral(
            "flags\t: fpu vme de pse tsc msr sse sse2 ssse3 fma cx16 sse4_1 sse4_2 movbe popcnt "
            "aes xsave avx f16c rdrand lahf_lm abm sse4a misalignsse 3dnowprefetch bmi1 avx2 "
            "smep bmi2 rdseed adx clflushopt sha_ni xsaveopt clzero");
    }
    static QString alderLakeFlags() {  // the 12900K this project builds on
        return QStringLiteral(
            "flags\t: fpu vme de pse tsc msr sse sse2 ssse3 fma cx16 sse4_1 sse4_2 movbe popcnt "
            "aes xsave avx f16c rdrand lahf_lm abm 3dnowprefetch bmi1 avx2 smep bmi2 rdseed adx "
            "clflushopt sha_ni xsaveopt serialize waitpkg movdiri movdir64b avx_vnni");
    }

    void archVariantBroadwellRunsOnZen() {
        // The point of choosing broadwell for the AMD hosts: everything it needs is present.
        QVERIFY(missingArchVariantFlags(QStringLiteral("broadwell"), zen1Flags()).isEmpty());
        QVERIFY(missingArchVariantFlags(QStringLiteral("haswell"), zen1Flags()).isEmpty());
        // ...and RTM/HLE must NOT be demanded, or this exact case would refuse. Zen has neither,
        // and a compiler emits neither without intrinsics.
        const QStringList want = archVariantRequiredFlags(QStringLiteral("broadwell"));
        QVERIFY(!want.contains(QStringLiteral("rtm")));
        QVERIFY(!want.contains(QStringLiteral("hle")));
    }

    void archVariantAlderlakeRefusedOnZen() {
        const QStringList missing =
            missingArchVariantFlags(QStringLiteral("alderlake"), zen1Flags());
        QVERIFY(!missing.isEmpty());
        // Name them, so the refusal can say WHY rather than "unsupported".
        for (const char *f : {"avx_vnni", "serialize", "movdiri", "movdir64b", "waitpkg"})
            QVERIFY2(missing.contains(QLatin1String(f)), f);
        // ...and it runs on the machine it was built for.
        QVERIFY(missingArchVariantFlags(QStringLiteral("alderlake"), alderLakeFlags()).isEmpty());
    }

    void archVariantStoneyridgeIsATrapForAmd() {
        // soong's only AMD-named variant maps to -march=bdver4, whose XOP/FMA4/TBM Zen REMOVED.
        // Picking it because it sounds like the right vendor must be refused, not rewarded.
        const QStringList missing =
            missingArchVariantFlags(QStringLiteral("stoneyridge"), zen1Flags());
        for (const char *f : {"xop", "fma4", "tbm"})
            QVERIFY2(missing.contains(QLatin1String(f)), f);
    }

    void archVariantNeverRefusesOnIgnorance() {
        // An unknown variant, the baseline, and an unreadable probe must all produce NO refusal.
        // Refusing on ignorance is how a preflight earns its deletion (bd remora-4ei.19).
        QVERIFY(archVariantRequiredFlags(QStringLiteral("x86_64")).isEmpty());
        QVERIFY(archVariantRequiredFlags(QStringLiteral("some-future-variant")).isEmpty());
        QVERIFY(archVariantRequiredFlags(QString()).isEmpty());
        QVERIFY(missingArchVariantFlags(QStringLiteral("alderlake"), QString()).isEmpty());
        QVERIFY(missingArchVariantFlags(QStringLiteral("alderlake"), QStringLiteral("  ")).isEmpty());
    }

    void archVariantNeverRefusesAnEmptyFlagsBody() {
        // A flags line whose label survived but whose body did not carries no flag tokens: it is
        // the same not-knowing as an unreadable line, and must not read as "the CPU lacks avx2".
        for (const QString &line : {QStringLiteral("flags\t:"), QStringLiteral("flags\t: ")}) {
            QVERIFY2(missingArchVariantFlags(QStringLiteral("alderlake"), line).isEmpty(),
                     qPrintable(line));
            QVERIFY2(archVariantRefusal(QStringLiteral("alderlake"), line,
                                        QStringLiteral("remora:test"), QStringLiteral("this host"))
                         .isEmpty(),
                     qPrintable(line));
        }
    }

    // THE REGRESSION THAT ALMOST SHIPPED, and the reason the fixtures above are measured rather
    // than derived from the ISA. -march=alderlake enables -mcldemote, so an ISA-manual reading of
    // the requirement list includes CLDEMOTE — but Intel fuses CLDEMOTE OFF on consumer Alder Lake,
    // and this project's own 12900K build host does not report it. Requiring it refused an
    // alderlake image on the machine that built it. Reads its flags from THIS host at run time, so
    // it cannot be satisfied by a fixture that agrees with a mistake.
    void archVariantNeverRefusesTheHostThatBuiltIt() {
        SKIP_ON_WINDOWS("reads this host's /proc/cpuinfo, which only Linux has");
        QFile f(QStringLiteral("/proc/cpuinfo"));
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) QSKIP("no /proc/cpuinfo");
        // readAll(), NOT a while(!atEnd()) loop: QFile::atEnd() consults size(), procfs reports
        // size 0, so the loop exits on the first test and the check SKIPS on a host that has the
        // data. It did exactly that here before this comment existed — a silent false pass.
        const QString all = QString::fromUtf8(f.readAll());
        QString line;
        for (const QString &l : all.split(QLatin1Char('\n')))
            if (l.startsWith(QLatin1String("flags"))) { line = l; break; }
        if (line.isEmpty()) QSKIP("no flags line in /proc/cpuinfo");
        // Whatever this machine is, every variant it could plausibly be asked to build for must
        // either be satisfied or be a variant it genuinely is not. The load-bearing case is that a
        // host is never refused a build tuned for its OWN uarch — so check the variant this tree
        // actually uses when the host reports the ISA for it.
        const bool isAlderLake = line.contains(QLatin1String(" avx_vnni"))
                                 && line.contains(QLatin1String(" serialize"));
        if (isAlderLake)
            QVERIFY2(missingArchVariantFlags(QStringLiteral("alderlake"), line).isEmpty(),
                     qPrintable(QStringLiteral("alderlake refused on an Alder Lake host, missing: ")
                                + missingArchVariantFlags(QStringLiteral("alderlake"), line)
                                      .join(QLatin1Char(' '))));
        // x86-64-v3 is the portable target and must pass on any host new enough to run this build.
        if (line.contains(QLatin1String(" avx2")))
            QVERIFY2(missingArchVariantFlags(QStringLiteral("broadwell"), line).isEmpty(),
                     qPrintable(QStringLiteral("broadwell refused on an AVX2 host, missing: ")
                                + missingArchVariantFlags(QStringLiteral("broadwell"), line)
                                      .join(QLatin1Char(' '))));
    }

    void archVariantMatchesWholeTokens() {
        // "avx" is a prefix of "avx2" and "avx_vnni": a substring test would pass a CPU that has
        // neither of the things actually required.
        const QString avxOnly = QStringLiteral("flags\t: fpu sse sse2 avx");
        const QStringList missing = missingArchVariantFlags(QStringLiteral("broadwell"), avxOnly);
        QVERIFY(missing.contains(QStringLiteral("avx2")));
        // sandybridge asks only for avx, and this line genuinely has it.
        QVERIFY(missingArchVariantFlags(QStringLiteral("sandybridge"), avxOnly).isEmpty());
    }

    // The rows no other test sees refuse. A typo in one of their names would make that variant ask
    // for nothing, and the deploy would then ship an image that SIGILLs on a CPU without the ISA.
    void archVariantAliasAndPreHaswellRows() {
        // skylake and pantherlake share their neighbours' lists. Both sides must be non-empty, or
        // the comparison would pass with both rows silently gone.
        const QStringList broadwell = archVariantRequiredFlags(QStringLiteral("broadwell"));
        const QStringList alderlake = archVariantRequiredFlags(QStringLiteral("alderlake"));
        QVERIFY(!broadwell.isEmpty());
        QVERIFY(!alderlake.isEmpty());
        QCOMPARE(archVariantRequiredFlags(QStringLiteral("skylake")), broadwell);
        QCOMPARE(archVariantRequiredFlags(QStringLiteral("pantherlake")), alderlake);

        // ivybridge: avx present, f16c absent -> exactly f16c. avx2 does not stand in for it.
        QCOMPARE(missingArchVariantFlags(QStringLiteral("ivybridge"),
                                         QStringLiteral("flags\t: fpu sse sse2 sse4_2 avx avx2")),
                 QStringList{QStringLiteral("f16c")});
        // sandybridge: no avx token, only longer names that begin with it -> exactly avx, which a
        // substring match would miss.
        QCOMPARE(missingArchVariantFlags(QStringLiteral("sandybridge"),
                                         QStringLiteral("flags\t: fpu sse sse2 sse4_2 avx2 avx_vnni")),
                 QStringList{QStringLiteral("avx")});
        // ...and a pre-AVX CPU lacks both of ivybridge's, in the table's order.
        QCOMPARE(missingArchVariantFlags(QStringLiteral("ivybridge"),
                                         QStringLiteral("flags\t: fpu sse sse2 sse4_2")),
                 (QStringList{QStringLiteral("avx"), QStringLiteral("f16c")}));
    }

    // bd remora-bm7.13 — the wiring's half of the contract. The refusal TEXT is tested because it is
    // the only thing a person sees at the moment of refusal, and a message that does not name the
    // flags is indistinguishable from the "unsupported, somehow" failure this replaces.
    void archVariantRefusalNamesTheFlagsAndTheImage() {
        const QString r = archVariantRefusal(QStringLiteral("alderlake"), zen1Flags(),
                                             QStringLiteral("remora24:x86_64-gapps-alderlake"),
                                             QStringLiteral("user@amd-host-a"));
        QVERIFY(!r.isEmpty());
        QVERIFY(r.contains(QLatin1String("remora24:x86_64-gapps-alderlake")));
        QVERIFY(r.contains(QLatin1String("alderlake")));
        QVERIFY(r.contains(QLatin1String("user@amd-host-a")));
        for (const char *f : {"avx_vnni", "serialize", "waitpkg"})
            QVERIFY2(r.contains(QLatin1String(f)), f);
    }

    // The three ways of not knowing, each of which used to be a real image on a real host: an image
    // built before the stamp existed, a variant added to soong after this table, and a host whose
    // /proc/cpuinfo the probe could not read (an ssh hiccup reads exactly like this). All three must
    // deploy, unchanged — bd remora-4ei.19 deleted a preflight for doing otherwise.
    void archVariantRefusalIsSilentOnEveryUnknown() {
        const QString tag = QStringLiteral("remora24:x86_64-gapps");
        QVERIFY(archVariantRefusal(QString(), zen1Flags(), tag, QStringLiteral("h")).isEmpty());
        QVERIFY(archVariantRefusal(QStringLiteral("some-future-variant"), zen1Flags(), tag,
                                   QStringLiteral("h"))
                    .isEmpty());
        QVERIFY(archVariantRefusal(QStringLiteral("x86_64"), zen1Flags(), tag,
                                   QStringLiteral("h"))
                    .isEmpty());
        QVERIFY(
            archVariantRefusal(QStringLiteral("alderlake"), QString(), tag, QStringLiteral("h"))
                .isEmpty());
        // ...and the case the whole mechanism is FOR still refuses, so the four above are not
        // passing because the function does nothing.
        QVERIFY(!archVariantRefusal(QStringLiteral("alderlake"), zen1Flags(), tag,
                                    QStringLiteral("h"))
                     .isEmpty());
    }

    // The shared image fetch (vendor/release/catalog.py: `remora images fetch`, the workspace's
    // Official downloads, Android's update-watch) releases its downloaded archive once the image is
    // imported and promoted, and only then. The lifecycle is the helper's own Python, so is its
    // regression; it runs from here, under this suite's isolated HOME.
    void imageFetchReleasesItsArchiveOnlyAfterImport() {
        SKIP_ON_WINDOWS("the helper is Linux tooling: python3 driving docker on the docker host");
        if (QStringLiteral(REMORA_PYTHON).isEmpty())
            QSKIP("no Python 3 interpreter was found at configure time");
        QProcess p;
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start(QStringLiteral(REMORA_PYTHON),
                {sourcePath(QStringLiteral("tests/test_public_images.py")),
                 QStringLiteral("ImportCache")});
        QVERIFY2(p.waitForFinished(120000), "the image-cache regression did not finish");
        const QByteArray out = p.readAll();
        QVERIFY2(p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0, out.constData());
    }

    // The receipt preflight any release prune would need first: a receipt that lacks its
    // rollback fields is unknown rollback state, never a first install that holds nothing back.
    void imageReceiptRetentionRefusesMissingRollbackFields() {
        SKIP_ON_WINDOWS("the helper is Linux tooling: python3 driving docker on the docker host");
        if (QStringLiteral(REMORA_PYTHON).isEmpty())
            QSKIP("no Python 3 interpreter was found at configure time");
        QProcess p;
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start(QStringLiteral(REMORA_PYTHON),
                {sourcePath(QStringLiteral("tests/test_public_images.py")),
                 QStringLiteral("ReleaseReceiptRetention")});
        QVERIFY2(p.waitForFinished(120000), "the receipt-retention regression did not finish");
        const QByteArray out = p.readAll();
        QVERIFY2(p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0, out.constData());
    }

    // The release-tag decision a prune would act on: only an image fetch replaced, by its own
    // rollback alias, that no receipt and no container holds; anything unknown selects nothing.
    void imageReleaseRetentionSelectsOnlyOwnedObsoleteTags() {
        SKIP_ON_WINDOWS("the helper is Linux tooling: python3 driving docker on the docker host");
        if (QStringLiteral(REMORA_PYTHON).isEmpty())
            QSKIP("no Python 3 interpreter was found at configure time");
        QProcess p;
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start(QStringLiteral(REMORA_PYTHON),
                {sourcePath(QStringLiteral("tests/test_public_images.py")),
                 QStringLiteral("ReleaseRetention")});
        QVERIFY2(p.waitForFinished(120000), "the release-retention regression did not finish");
        const QByteArray out = p.readAll();
        QVERIFY2(p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0, out.constData());
    }

    // bd remora-8tpz: --codec reached avcodec_find_encoder_by_name with any explicit name, so the
    // host's ffmpeg could open an encoder Remora never uses — ffv1_vulkan among them. The encoder's
    // main() runs this gate before it opens any device; this drives the same function.
    void hostEncoderRefusesCodecsOutsideItsAllowList() {
        QVERIFY(!remora_encoder_name_allowed("ffv1_vulkan"));
        QVERIFY(!remora_encoder_name_allowed("ffv1"));
        QVERIFY(!remora_encoder_name_allowed(""));
        QVERIFY(!remora_encoder_name_allowed(nullptr));
        // exact match only: neither a prefix nor a case variant of an allowed name gets through
        QVERIFY(!remora_encoder_name_allowed("hevc_vulkan "));
        QVERIFY(!remora_encoder_name_allowed("HEVC"));
        // ...and every backend it already drove still passes, so the gate is not refusing all
        for (const char *n : {"hevc", "h265", "h264", "avc", "hevc_vulkan", "hevc_nvenc",
                              "h264_vulkan", "h264_nvenc", "av1_vulkan", "av1_nvenc"})
            QVERIFY2(remora_encoder_name_allowed(n), n);
    }

    // FFmpeg's V4L2 memory-to-memory encoders (reported, unverified, CVE-2026-125270) are not on
    // the host encoder's explicit name list, remora_encoder_names: pin that the list never gains
    // one. The list is read from the header, not copied, so an addition fails here. This pins the
    // list only; it does not exercise what FFmpeg itself picks at runtime.
    void hostEncoderNeverSelectsV4l2M2m() {
        const QByteArray suffix("_v4l2m2m");
        const size_t count = sizeof(remora_encoder_names) / sizeof(remora_encoder_names[0]);
        QVERIFY(count > 0);
        for (size_t i = 0; i < count; i++) {
            const QByteArray name(remora_encoder_names[i]);
            QVERIFY2(!name.toLower().endsWith(suffix),
                     qPrintable(QStringLiteral("remora_encoder_names[%1] is \"%2\", a V4L2 M2M "
                                               "encoder; the host encoder must not offer one")
                                    .arg(i)
                                    .arg(QString::fromLatin1(name))));
        }
    }

    // The mirror's recorder only remuxes the packets it is handed: it maps codec ids for the
    // streams' parameters and opens no FFmpeg encoder, so it has no encoder candidates at all, and
    // no V4L2 M2M one (reported, unverified, CVE-2026-125270). Its source is read from the
    // checkout; a missing or empty one fails rather than passing for want of anything to find.
    void recorderOpensNoEncoder() {
        const QByteArray cpp("#include \"Recorder.h\"\n"
                             "bool Recorder::open() { return avformat_new_stream(fmt_, nullptr); }\n");
        const QByteArray h("class Recorder { public: bool open(); };\n");
        // the fixture alone is clean, and a comment naming what is refused selects nothing
        QVERIFY(recorderSourceFaults(cpp, h).isEmpty());
        QVERIFY(recorderSourceFaults(cpp + "// never avcodec_open2(c) or h264_v4l2m2m\n", h).isEmpty());
        // a member that only a comment, a string or a longer class name holds is not defined, and
        // that alone is the fault
        for (const char *elsewhere : {"// bool Recorder::open() { return true; }\n",
                                      "/* bool Recorder::open()\n { return true; } */\n",
                                      "const char *n = \"Recorder::open() {\";\n",
                                      "bool AudioRecorder::open() { return true; }\n"})
            QCOMPARE(recorderSourceFaults(QByteArray("int main() { return 0; }\n") + elsewhere, h),
                     QStringList{QStringLiteral("Recorder.cpp defines no Recorder member")});
        const QList<std::tuple<const char *, QByteArray, QByteArray>> faulty = {
            {"unreadable", readSource(sourcePath(QStringLiteral("src/mirror/no-such-file.cpp"))), h},
            {"unreadable header", cpp, readSource(sourcePath(QStringLiteral("src/mirror/no-such-file.h")))},
            {"a directory", readSource(sourcePath(QStringLiteral("src/mirror"))), h},
            {"empty", QByteArray(), h},
            {"empty header", cpp, QByteArray()},
            {"blank", QByteArray(" \n\t\n"), h},
            {"blank header", cpp, QByteArray(" \n\t\n")},
            {"only a comment", QByteArray("// Recorder::open() {}\n"), h},
            {"not the recorder", QByteArray("int main() { return 0; }\n"), h},
            {"an encoder by id", cpp + "auto *e = avcodec_find_encoder(AV_CODEC_ID_H264);\n", h},
            {"an encoder by name", cpp + "auto *e = avcodec_find_encoder_by_name (\"libx264\");\n", h},
            {"an encoder opened", cpp + "int r = avcodec_open2(c, e, nullptr);\n", h},
            {"an encoder in the header", cpp, h + "inline void f() { avcodec_open2(c, e, nullptr); }\n"},
            {"a V4L2 M2M name", cpp + "const char *n = \"h264_v4l2m2m\";\n", h},
            {"a V4L2 M2M name, upper case", cpp + "const char *n = \"HEVC_V4L2M2M\";\n", h},
        };
        for (const auto &[what, c, hh] : faulty) QVERIFY2(!recorderSourceFaults(c, hh).isEmpty(), what);

        const QString cppPath = sourcePath(QStringLiteral("src/mirror/Recorder.cpp"));
        const QString hPath = sourcePath(QStringLiteral("src/mirror/Recorder.h"));
        const QStringList faults = recorderSourceFaults(readSource(cppPath), readSource(hPath));
        QVERIFY2(faults.isEmpty(),
                 qPrintable(cppPath + QStringLiteral(": ") + faults.join(QStringLiteral("; "))));
    }

    // The Windows host agent's encoder list, encoderCandidates() in WinStream.cpp, offers no V4L2
    // M2M encoder (reported, unverified, CVE-2026-125270). That file is built only for Windows, so
    // the list is read from the checkout's source; a missing definition or one naming no encoder
    // fails, so a rename or a move cannot pass for want of anything to find. This pins the list
    // only, not what FFmpeg itself picks at runtime.
    void winHostAgentEncoderCandidatesHaveNoV4l2M2m() {
        const QByteArray def(
            "QStringList encoderCandidates(const QString &codec) {\n"
            "    const QStringList h264{QStringLiteral(\"h264_nvenc\"), QStringLiteral(\"h264_mf\")};\n"
            "    if (codec != QLatin1String(\"h265\")) return h264;\n"
            "    return QStringList{QStringLiteral(\"hevc_nvenc\")} + h264;\n}\n");
        const QByteArray call("void S::start() { for (const QString &n : encoderCandidates(p_.codec)) {\n"
                              "    use(\"h264_v4l2m2m\"); } }\n");
        // the reading finds what it looks for, so the real source's clean result means something
        const WinEncoderCandidates fixture = winEncoderCandidates(def + call);
        QVERIFY2(fixture.faults.isEmpty(), qPrintable(fixture.faults.join(QStringLiteral("; "))));
        QCOMPARE(fixture.names, (QStringList{QStringLiteral("h264_nvenc"), QStringLiteral("h264_mf"),
                                             QStringLiteral("h265"), QStringLiteral("hevc_nvenc")}));
        // a commented-out V4L2 M2M name is not on the list
        QVERIFY(winEncoderCandidates(QByteArray(def).replace("QStringLiteral(\"h264_mf\")",
                                                             "/* QStringLiteral(\"h264_v4l2m2m\") */ "
                                                             "QStringLiteral(\"h264_mf\")"))
                    .faults.isEmpty());
        // a declaration and a call ahead of the definition are not read in its place
        const QByteArray decl("QStringList encoderCandidates(const QString &codec);\n");
        const WinEncoderCandidates later = winEncoderCandidates(decl + call + def);
        QVERIFY2(later.faults.isEmpty(), qPrintable(later.faults.join(QStringLiteral("; "))));
        QCOMPARE(later.names, fixture.names);

        const QList<std::pair<const char *, QByteArray>> faulty = {
            {"unreadable", readSource(sourcePath(QStringLiteral("src/hostagent/win/no-such-file.cpp")))},
            {"a directory", readSource(sourcePath(QStringLiteral("src/hostagent/win")))},
            {"empty", QByteArray()},
            {"blank", QByteArray(" \n\t\n")},
            {"renamed", QByteArray(def).replace("encoderCandidates", "videoEncoders")},
            {"renamed to a longer name", QByteArray(def).replace("encoderCandidates", "encoderCandidatesFor")},
            {"only called, not defined", call},
            {"declared, not defined", decl},
            {"declared and called, not defined", decl + QByteArray(call).replace("h264_v4l2m2m", "h264_nvenc")},
            {"defined only in a comment", "/*\n" + def + "*/\n"},
            {"never closed", QByteArray(def).replace("h264;\n}", "h264;\n")},
            {"no encoder named",
             QByteArray("QStringList encoderCandidates(const QString &codec) {\n"
                         "    if (codec != QLatin1String(\"h265\")) return kH264;\n    return kAll;\n}\n")},
            {"a V4L2 M2M encoder", QByteArray(def).replace("h264_mf", "h264_v4l2m2m")},
            {"a V4L2 M2M encoder, upper case", QByteArray(def).replace("hevc_nvenc", "HEVC_V4L2M2M")},
            {"a V4L2 M2M encoder, padded", QByteArray(def).replace("h264_mf", "h264_v4l2m2m ")},
            {"a V4L2 M2M encoder after a brace in a string",
             QByteArray(def).replace("QStringLiteral(\"hevc_nvenc\")",
                                     "QStringLiteral(\"}}\"), QStringLiteral(\"hevc_v4l2m2m\")")},
        };
        for (const auto &[what, src] : faulty)
            QVERIFY2(!winEncoderCandidates(src).faults.isEmpty(), what);

        const QString path = sourcePath(QStringLiteral("src/hostagent/win/WinStream.cpp"));
        const WinEncoderCandidates real = winEncoderCandidates(readSource(path));
        QVERIFY2(real.faults.isEmpty(),
                 qPrintable(path + QStringLiteral(": ") + real.faults.join(QStringLiteral("; "))));
        QVERIFY(real.names.contains(QStringLiteral("h264_nvenc")));
    }

    // FFmpeg's Intel Quick Sync (QSV) encoders are a backend Remora never selects either. Three
    // ways one could arrive, each pinned: an explicit --codec name on the encoder's own list (read
    // from the header, not copied); a QSV hardware device the encoder creates; a QSV name or device
    // string written into the encoder source, which the --codec gate never sees — resolve_codec's
    // automatic choice above all (qsvSourceFaults). The source is read from the checkout, and a
    // missing or empty one fails rather than passing for want of anything to find.
    void hostEncoderNeverSelectsQsv() {
        const size_t count = sizeof(remora_encoder_names) / sizeof(remora_encoder_names[0]);
        QVERIFY(count > 0);
        for (size_t i = 0; i < count; i++) {
            const QByteArray name(remora_encoder_names[i]);
            QVERIFY2(!name.toLower().endsWith("_qsv"),
                     qPrintable(QStringLiteral("remora_encoder_names[%1] is \"%2\", a QSV encoder; "
                                               "the host encoder must not offer one")
                                    .arg(i)
                                    .arg(QString::fromLatin1(name))));
        }
        QVERIFY(!remora_encoder_name_allowed("hevc_qsv"));
        QVERIFY(!remora_encoder_name_allowed("h264_qsv"));
        QVERIFY(!remora_encoder_name_allowed("av1_qsv"));

        // the check finds what it looks for, so the real source's clean result means something
        const QByteArray head("#include \"remora-encoder-names.h\"\n"
                              "int main(void) { return !remora_encoder_name_allowed(codec_name); }\n");
        const QByteArray resolveOk("static const char *\nresolve_codec(const char *requested)\n"
                                   "{\n   return \"hevc_vulkan\";\n}\n");
        QVERIFY(qsvSourceFaults(head + resolveOk).isEmpty());  // the fixture alone is clean
        const QList<std::pair<const char *, QByteArray>> faulty = {
            {"unreadable", readSource(sourcePath(QStringLiteral("vendor/native/no-such-file.c")))},
            {"empty", QByteArray()},
            {"blank", QByteArray(" \n\t\n")},
            {"a QSV device", head + resolveOk + "int d(void) { return AV_HWDEVICE_TYPE_qsv; }\n"},
            {"a QSV device by name", head + resolveOk + "int d(void) { return find(\"qsv\"); }\n"},
            {"an automatic QSV choice",
             head + "static const char *\nresolve_codec(const char *requested)\n"
                    "{\n   if (intel) return \"HEVC_QSV\";\n   return \"hevc_vulkan\";\n}\n"},
            {"no resolve_codec", head},
            {"no --codec gate", resolveOk},
        };
        for (const auto &[what, src] : faulty)
            QVERIFY2(!qsvSourceFaults(src).isEmpty(), what);

        const QString path = sourcePath(QStringLiteral("vendor/native/remora-frame-encoder.c"));
        const QStringList faults = qsvSourceFaults(readSource(path));
        QVERIFY2(faults.isEmpty(),
                 qPrintable(path + QStringLiteral(": ") + faults.join(QStringLiteral("; "))));
    }

    // FFmpeg's zmq and azmq filters open a command socket on the graph they sit in, and sendcmd,
    // asendcmd, avfilter_graph_send_command and avfilter_process_command change a running graph's
    // parameters; the host encoder's graph uses none of them (reported, unverified,
    // CVE-2026-135733 and CVE-2026-135739). Its filters and any graph descriptions are read from
    // remora-frame-encoder.c as the checkout carries it (filterGraphUse), with comments ignored; a
    // missing or empty source, or one that looks up no filter, fails rather than passing for want
    // of anything to find. The filters it uses today stay pinned, in order.
    void hostEncoderFilterGraphTakesNoRuntimeCommands() {
        // the reading finds what it looks for, so the real source's clean result means something
        const QByteArray graph(
            "static void build(struct enc *e)\n{\n"
            "   e->src = avfilter_graph_alloc_filter(e->graph, avfilter_get_by_name(\"buffer\"), \"in\");\n"
            "   err = avfilter_graph_create_filter(&s, avfilter_get_by_name( \"scale_vulkan\" ),\n"
            "                                      \"scale\", args, NULL, e->graph);\n"
            "   err = avfilter_graph_create_filter(&e->sink, avfilter_get_by_name(\"buffersink\"),\n"
            "                                      \"out\", NULL, NULL, e->graph);\n}\n");
        const QStringList pinned = {QStringLiteral("buffer"), QStringLiteral("scale_vulkan"),
                                    QStringLiteral("buffersink")};
        const QList<std::pair<const char *, QByteArray>> clean = {
            {"the graph alone", graph},
            {"call-shaped examples in comments",
             "/* never avfilter_get_by_name(\"zmq\"), nor\n"
             " * avfilter_graph_send_command(g, \"scale\", \"w\", \"9\", NULL, 0, 0); */\n" +
                 graph + "// avfilter_graph_parse2(g, \"azmq,sendcmd\", &in, &out);\n"
                         "// avfilter_process_command(f, \"h\", \"9\", NULL, 0, 0);\n"},
            {"an unclosed call in a comment", graph + "// avfilter_get_by_name(\n"},
            {"the names in a log message",
             graph + "static const char *m = \"no zmq; avfilter_graph_send_command(\";\n"},
        };
        for (const auto &[what, src] : clean) {
            const FilterGraphUse u = filterGraphUse(src);
            QVERIFY2(u.faults.isEmpty(), qPrintable(QLatin1String(what) + QStringLiteral(": ") +
                                                    u.faults.join(QStringLiteral("; "))));
            QVERIFY2(u.names == pinned, what);
            QVERIFY2(u.descriptions.isEmpty(), what);
        }
        const QByteArray tail("}\n");
        const QByteArray open = graph.chopped(tail.size());  // inside build(), before its brace
        const FilterGraphUse parsed =
            filterGraphUse(open + "   avfilter_graph_parse2(e->graph, \"scale=1:1,\"\n"
                                  "                         \"format=nv12\", &in, &out);\n" + tail);
        QVERIFY2(parsed.faults.isEmpty(), qPrintable(parsed.faults.join(QStringLiteral("; "))));
        QCOMPARE(parsed.descriptions, QStringList{QStringLiteral("scale=1:1,format=nv12")});

        const QList<std::pair<const char *, QByteArray>> faulty = {
            {"unreadable", readSource(sourcePath(QStringLiteral("vendor/native/no-such-file.c")))},
            {"empty", QByteArray()},
            {"blank", QByteArray(" \n\t\n")},
            {"comments only", "/* avfilter_get_by_name(\"buffer\"); */\n// avfilter_get_by_name(\"buffersink\");\n"},
            {"no filter looked up", QByteArray("int main(void) { return 0; }\n")},
            {"a zmq filter", open + "   f = avfilter_get_by_name(\"zmq\");\n" + tail},
            {"an azmq filter", open + "   f = avfilter_get_by_name(\"azmq\");\n" + tail},
            {"a sendcmd filter", open + "   f = avfilter_get_by_name(\"sendcmd\");\n" + tail},
            {"an asendcmd filter", open + "   f = avfilter_get_by_name(\"asendcmd\");\n" + tail},
            {"a zmq filter in upper case", open + "   f = avfilter_get_by_name(\"ZMQ\");\n" + tail},
            {"a zmq filter only", "f = avfilter_get_by_name(\"zmq\");\n"},
            {"a zmq filter after a string holding //",
             open + "   log(\"a // b\"); f = avfilter_get_by_name(\"zmq\");\n" + tail},
            {"a zmq filter after a comment", open + "   /* */ f = avfilter_get_by_name(\"zmq\");\n" + tail},
            {"zmq in a parsed description",
             open + "   avfilter_graph_parse2(e->graph, \"scale=1:1,zmq\", &in, &out);\n" + tail},
            {"azmq in a parse_ptr description",
             open + "   avfilter_graph_parse_ptr(e->graph, \"azmq=bind_address=tcp\\\\\\\\://*\\\\\\\\:5555\",\n"
                    "                            &in, &out, NULL);\n" + tail},
            {"sendcmd in a parse description",
             open + "   avfilter_graph_parse(e->graph, \"sendcmd=f=c.txt\", in, out, NULL);\n" + tail},
            {"zmq split across concatenated literals",
             open + "   avfilter_graph_segment_parse(e->graph, \"z\" \"mq\", 0, &seg);\n" + tail},
            {"a description built at run time",
             open + "   avfilter_graph_parse2(e->graph, desc, &in, &out);\n" + tail},
            {"a filter named at run time", open + "   f = avfilter_get_by_name(name);\n" + tail},
            {"a filter named through a macro",
             "#define CMD \"zmq\"\n" + open + "   f = avfilter_get_by_name(CMD);\n" + tail},
            {"a filter named with an escape", open + "   f = avfilter_get_by_name(\"z\\x6dq\");\n" + tail},
            {"the lookup taken by address", open + "   lookup = avfilter_get_by_name;\n" + tail},
            {"every filter iterated", open + "   while ((f = av_filter_iterate(&it))) use(f);\n" + tail},
            {"an unclosed lookup", open + "   f = avfilter_get_by_name(\"zmq\";\n" + tail},
            {"avfilter_graph_send_command",
             open + "   avfilter_graph_send_command(e->graph, \"scale\", \"w\", \"9\", NULL, 0, 0);\n" + tail},
            {"avfilter_process_command",
             open + "   avfilter_process_command(f, \"h\", \"9\", NULL, 0, 0);\n" + tail},
            {"avfilter_graph_send_command taken by address",
             open + "   send = &avfilter_graph_send_command;\n" + tail},
            {"avfilter_graph_send_command after a comment",
             open + "   /* x */ avfilter_graph_send_command (e->graph, t, c, a, NULL, 0, 0);\n" + tail},
        };
        for (const auto &[what, src] : faulty)
            QVERIFY2(!filterGraphUse(src).faults.isEmpty(), what);

        const QString path = sourcePath(QStringLiteral("vendor/native/remora-frame-encoder.c"));
        const FilterGraphUse real = filterGraphUse(readSource(path));
        QVERIFY2(real.faults.isEmpty(),
                 qPrintable(path + QStringLiteral(": ") + real.faults.join(QStringLiteral("; "))));
        // what it uses today, in order, and no graph description at all
        QCOMPARE(real.names, pinned);
        QCOMPARE(real.descriptions, QStringList());
    }

    // FFmpeg's deflicker filter (vf_deflicker.c) and the filter whose source defines
    // filter_slice_rgba_planar, colorchannelmixer (vf_colorchannelmixer.c), are named in reported,
    // unverified libavfilter memory-safety faults, CVE-2026-135734 and CVE-2026-135735; which
    // filter owns that function is also from the report and FFmpeg's layout, not checked against a
    // source tree here. The host encoder's graph uses neither: every filter it looks up and every
    // graph description it parses, read from remora-frame-encoder.c as the checkout carries it
    // (filterGraphUse), holds neither name in any case, and the reading has no faults, so a name or
    // description built at run time can never pass as clean.
    void hostEncoderFilterGraphAvoidsDeflickerAndColorchannelmixer() {
        const QStringList avoided = {QStringLiteral("deflicker"), QStringLiteral("colorchannelmixer")};
        auto hits = [&](const FilterGraphUse &u) {
            QStringList found;
            for (const QString &s : u.names + u.descriptions)
                for (const QString &f : avoided)
                    if (s.contains(f, Qt::CaseInsensitive)) found << f;
            return found;
        };
        // the reading finds what it looks for, so the real source's clean result means something
        const QByteArray open(
            "static void build(struct enc *e)\n{\n"
            "   e->src = avfilter_graph_alloc_filter(e->graph, avfilter_get_by_name(\"buffer\"), \"in\");\n"
            "   err = avfilter_graph_create_filter(&e->sink, avfilter_get_by_name(\"buffersink\"),\n"
            "                                      \"out\", NULL, NULL, e->graph);\n");
        const QByteArray tail("}\n");
        const QList<std::pair<const char *, QByteArray>> clean = {
            {"the graph alone", open + tail},
            {"the names in comments",
             "/* never avfilter_get_by_name(\"deflicker\") */\n" + open +
                 "   // avfilter_graph_parse2(g, \"colorchannelmixer=rr=1\", &in, &out);\n" + tail},
            {"the names in a log message",
             open + "   log(\"no deflicker, no colorchannelmixer\");\n" + tail},
            {"neighbouring filters", open + "   f = avfilter_get_by_name(\"colorspace\");\n"
                                            "   avfilter_graph_parse2(e->graph, \"colorlevels,flicker_free\", &in, &out);\n" +
                                         tail},
        };
        for (const auto &[what, src] : clean) {
            const FilterGraphUse u = filterGraphUse(src);
            QVERIFY2(u.faults.isEmpty(), qPrintable(QLatin1String(what) + QStringLiteral(": ") +
                                                    u.faults.join(QStringLiteral("; "))));
            QVERIFY2(hits(u).isEmpty(), what);
        }

        // each filter, however it reaches the graph, is both found and a fault naming it
        const QList<std::tuple<const char *, QString, QByteArray>> used = {
            {"a deflicker filter", QStringLiteral("deflicker"),
             open + "   f = avfilter_get_by_name(\"deflicker\");\n" + tail},
            {"a colorchannelmixer filter", QStringLiteral("colorchannelmixer"),
             open + "   f = avfilter_get_by_name(\"colorchannelmixer\");\n" + tail},
            {"a deflicker filter in upper case", QStringLiteral("deflicker"),
             open + "   f = avfilter_get_by_name(\"DEFLICKER\");\n" + tail},
            {"a colorchannelmixer filter in mixed case", QStringLiteral("colorchannelmixer"),
             open + "   f = avfilter_get_by_name(\"ColorChannelMixer\");\n" + tail},
            {"deflicker in a parse2 description", QStringLiteral("deflicker"),
             open + "   avfilter_graph_parse2(e->graph, \"scale=1:1,deflicker=size=5\", &in, &out);\n" + tail},
            {"colorchannelmixer in a parse_ptr description", QStringLiteral("colorchannelmixer"),
             open + "   avfilter_graph_parse_ptr(e->graph, \"colorchannelmixer=rr=0.5\",\n"
                    "                            &in, &out, NULL);\n" + tail},
            {"deflicker in a parse description", QStringLiteral("deflicker"),
             open + "   avfilter_graph_parse(e->graph, \"[in]deflicker[out]\", in, out, NULL);\n" + tail},
            {"deflicker split across concatenated literals", QStringLiteral("deflicker"),
             open + "   avfilter_graph_parse2(e->graph, \"scale=1:1,def\"\n"
                    "                         \"licker\", &in, &out);\n" + tail},
            {"colorchannelmixer split across concatenated literals", QStringLiteral("colorchannelmixer"),
             open + "   avfilter_graph_segment_parse(e->graph, \"colorchannel\" \"mixer\", 0, &seg);\n" + tail},
        };
        for (const auto &[what, filter, src] : used) {
            const FilterGraphUse u = filterGraphUse(src);
            QVERIFY2(hits(u).contains(filter), what);
            QVERIFY2(!u.faults.filter(QStringLiteral("a %1 filter").arg(filter)).isEmpty(),
                     qPrintable(QLatin1String(what) + QStringLiteral(": ") + u.faults.join(QStringLiteral("; "))));
        }
        // a name or description the reading cannot see is a fault, never a clean result
        const QList<std::pair<const char *, QByteArray>> unseen = {
            {"unreadable", readSource(sourcePath(QStringLiteral("vendor/native/no-such-file.c")))},
            {"empty", QByteArray()},
            {"no filter looked up", QByteArray("int main(void) { return 0; }\n")},
            {"a description built at run time",
             open + "   avfilter_graph_parse2(e->graph, desc, &in, &out);\n" + tail},
            {"a filter named at run time", open + "   f = avfilter_get_by_name(name);\n" + tail},
            {"a filter named through a macro",
             "#define F \"deflicker\"\n" + open + "   f = avfilter_get_by_name(F);\n" + tail},
            {"every filter iterated", open + "   while ((f = av_filter_iterate(&it))) use(f);\n" + tail},
        };
        for (const auto &[what, src] : unseen)
            QVERIFY2(!filterGraphUse(src).faults.isEmpty(), what);

        const QString path = sourcePath(QStringLiteral("vendor/native/remora-frame-encoder.c"));
        const FilterGraphUse real = filterGraphUse(readSource(path));
        QVERIFY2(real.faults.isEmpty(),
                 qPrintable(path + QStringLiteral(": ") + real.faults.join(QStringLiteral("; "))));
        QVERIFY2(hits(real).isEmpty(), qPrintable(path + QStringLiteral(": ") + hits(real).join(QStringLiteral(", "))));
    }

    // FFmpeg's dynaudnorm filter (af_dynaudnorm.c) is named in a reported, unverified libavfilter
    // heap out-of-bounds fault, CVE-2026-135743. The host encoder's graph does not use it: every
    // filter it looks up and every graph description it parses, read from remora-frame-encoder.c as
    // the checkout carries it (filterGraphUse), holds no dynaudnorm in any case, and the reading has
    // no faults, so a name or description built at run time can never pass as clean.
    void hostEncoderFilterGraphAvoidsDynaudnorm() {
        const QString filter = QStringLiteral("dynaudnorm");
        auto hit = [&](const FilterGraphUse &u) {
            for (const QString &s : u.names + u.descriptions)
                if (s.contains(filter, Qt::CaseInsensitive)) return true;
            return false;
        };
        const QByteArray open(
            "static void build(struct enc *e)\n{\n"
            "   e->src = avfilter_graph_alloc_filter(e->graph, avfilter_get_by_name(\"buffer\"), \"in\");\n"
            "   err = avfilter_graph_create_filter(&e->sink, avfilter_get_by_name(\"buffersink\"),\n"
            "                                      \"out\", NULL, NULL, e->graph);\n");
        const QByteArray tail("}\n");
        const QList<std::pair<const char *, QByteArray>> clean = {
            {"the graph alone", open + tail},
            {"the name in comments",
             "/* never avfilter_get_by_name(\"dynaudnorm\") */\n" + open +
                 "   // avfilter_graph_parse2(g, \"dynaudnorm=f=150\", &in, &out);\n" + tail},
            {"the name in a log message", open + "   log(\"no dynaudnorm here\");\n" + tail},
            {"neighbouring filters", open + "   f = avfilter_get_by_name(\"loudnorm\");\n"
                                            "   avfilter_graph_parse2(e->graph, \"speechnorm,dynaudio\", &in, &out);\n" +
                                         tail},
        };
        for (const auto &[what, src] : clean) {
            const FilterGraphUse u = filterGraphUse(src);
            QVERIFY2(u.faults.isEmpty(), qPrintable(QLatin1String(what) + QStringLiteral(": ") +
                                                    u.faults.join(QStringLiteral("; "))));
            QVERIFY2(!hit(u), what);
        }

        // however it reaches the graph, it is both found and a fault naming it
        const QList<std::pair<const char *, QByteArray>> used = {
            {"a dynaudnorm lookup", open + "   f = avfilter_get_by_name(\"dynaudnorm\");\n" + tail},
            {"a dynaudnorm lookup in upper case", open + "   f = avfilter_get_by_name(\"DYNAUDNORM\");\n" + tail},
            {"dynaudnorm in a parse2 description",
             open + "   avfilter_graph_parse2(e->graph, \"aresample=48000,dynaudnorm=f=150:g=15\", &in, &out);\n" + tail},
            {"dynaudnorm in a parse_ptr description",
             open + "   avfilter_graph_parse_ptr(e->graph, \"dynaudnorm\",\n"
                    "                            &in, &out, NULL);\n" + tail},
            {"dynaudnorm in a labelled parse description",
             open + "   avfilter_graph_parse(e->graph, \"[in]dynaudnorm[out]\", in, out, NULL);\n" + tail},
            {"dynaudnorm split across concatenated literals",
             open + "   avfilter_graph_parse2(e->graph, \"anull,dynaud\"\n"
                    "                         \"norm\", &in, &out);\n" + tail},
            {"dynaudnorm in a segment description",
             open + "   avfilter_graph_segment_parse(e->graph, \"dynaudnorm=p=0.5\", 0, &seg);\n" + tail},
        };
        for (const auto &[what, src] : used) {
            const FilterGraphUse u = filterGraphUse(src);
            QVERIFY2(hit(u), what);
            QVERIFY2(!u.faults.filter(QStringLiteral("a dynaudnorm filter")).isEmpty(),
                     qPrintable(QLatin1String(what) + QStringLiteral(": ") + u.faults.join(QStringLiteral("; "))));
        }
        // a name or description the reading cannot see is a fault, never a clean result
        const QList<std::pair<const char *, QByteArray>> unseen = {
            {"unreadable", readSource(sourcePath(QStringLiteral("vendor/native/no-such-file.c")))},
            {"empty", QByteArray()},
            {"no filter looked up", QByteArray("int main(void) { return 0; }\n")},
            {"a description built at run time",
             open + "   avfilter_graph_parse2(e->graph, desc, &in, &out);\n" + tail},
            {"a filter named through a macro",
             "#define F \"dynaudnorm\"\n" + open + "   f = avfilter_get_by_name(F);\n" + tail},
            {"a filter named with an escape", open + "   f = avfilter_get_by_name(\"dyn\\x61udnorm\");\n" + tail},
        };
        for (const auto &[what, src] : unseen)
            QVERIFY2(!filterGraphUse(src).faults.isEmpty(), what);

        const QString path = sourcePath(QStringLiteral("vendor/native/remora-frame-encoder.c"));
        const FilterGraphUse real = filterGraphUse(readSource(path));
        QVERIFY2(real.faults.isEmpty(),
                 qPrintable(path + QStringLiteral(": ") + real.faults.join(QStringLiteral("; "))));
        QVERIFY2(!hit(real), qPrintable(path));
    }

    // FFmpeg's image2 muxer (img2enc.c, write_packet) and nut muxer (nutenc.c, build_frame_code) are
    // named in reported, unverified libavformat faults, CVE-2026-135712 and CVE-2026-135716. No
    // remora source picks either by name: every output-format choice in src/, agent/ and
    // vendor/native/, read as the checkout carries it (muxerChoices), names neither, and the only
    // choice is the recorder's, which guesses the container from the recording path's extension.
    // Both default recording paths end in .mp4. A path the user gives (remora record <profile>
    // <file>, mirror --record=<file>, mirror_extra) is guessed as given, so this pins no more than
    // that: a .nut or image file name would still reach those muxers.
    void noSourcePicksTheImage2OrNutMuxer() {
        const QByteArray recorder(
            "bool Recorder::open(const QString &path) {\n"
            "    const QByteArray local = path.toLocal8Bit();\n"
            "    if (avformat_alloc_output_context2(&fmt_, nullptr, nullptr, local.constData()) < 0) return false;\n"
            "    log(fmt_->oformat->name);\n"
            "    return true;\n}\n");
        const QString guessed = QStringLiteral("avformat_alloc_output_context2 guessed from the file name");
        const QList<std::tuple<const char *, QByteArray, QStringList>> clean = {
            {"the recorder alone", recorder, {guessed}},
            {"the names in comments",
             "/* never avformat_alloc_output_context2(&c, NULL, \"nut\", p); */\n" + recorder +
                 "// av_guess_format(\"image2\", \"f-%03d.png\", NULL);\n",
             {guessed}},
            {"the names inside longer text", recorder + "static const char *m = \"no nut, image2 or img2 muxer\";\n",
             {guessed}},
            {"a named mp4 muxer",
             QByteArray("int f(void) { return avformat_alloc_output_context2(&c, NULL, \"mp4\", p); }\n"),
             {QStringLiteral("avformat_alloc_output_context2 \"mp4\"")}},
            {"a longer name holding nut", QByteArray("int f(void) { return av_guess_format(\"nutshell\", NULL, NULL) != 0; }\n"),
             {QStringLiteral("av_guess_format \"nutshell\"")}},
            {"a literal mkv file", QByteArray("int f(void) { return av_guess_format(NULL, \"rec.mkv\", NULL) != 0; }\n"),
             {QStringLiteral("av_guess_format guessed from \"rec.mkv\"")}},
            {"a longer extension holding nut",
             QByteArray("int f(void) { return av_guess_format(NULL, \"rec.nuts\", NULL) != 0; }\n"),
             {QStringLiteral("av_guess_format guessed from \"rec.nuts\"")}},
            {"a png named outside any muxer choice", recorder + "static const char *icon = \"splash.png\";\n", {guessed}},
            {"no muxer at all", QByteArray("int main(void) { return 0; }\n"), {}},
        };
        for (const auto &[what, src, picks] : clean) {
            const MuxerChoices c = muxerChoices(src);
            QVERIFY2(c.faults.isEmpty(), qPrintable(QLatin1String(what) + QStringLiteral(": ") +
                                                    c.faults.join(QStringLiteral("; "))));
            QVERIFY2(c.picks == picks, qPrintable(QLatin1String(what) + QStringLiteral(": ") +
                                                  c.picks.join(QStringLiteral("; "))));
        }

        const QByteArray fn("int f(void) {\n");
        const QByteArray end("}\n");
        const QList<std::pair<const char *, QByteArray>> faulty = {
            {"a nut muxer by name", fn + "   avformat_alloc_output_context2(&c, NULL, \"nut\", p);\n" + end},
            {"a nut muxer in upper case", fn + "   avformat_alloc_output_context2(&c, nullptr, \"NUT\", p);\n" + end},
            {"an image2 muxer by name", fn + "   avformat_alloc_output_context2(&c, NULL, \"image2\", p);\n" + end},
            {"an image2pipe muxer by name", fn + "   avformat_alloc_output_context2(&c, NULL, \"image2pipe\", p);\n" + end},
            {"an img2 name", fn + "   avformat_alloc_output_context2(&c, NULL, \"img2\", p);\n" + end},
            {"a nut muxer split across literals", fn + "   avformat_alloc_output_context2(&c, NULL, \"n\" \"ut\", p);\n" + end},
            {"a nut guess by name", fn + "   o = av_guess_format(\"nut\", NULL, NULL);\n" + end},
            {"a nut file name", fn + "   o = av_guess_format(NULL, \"out.nut\", NULL);\n" + end},
            {"a nut file name in upper case", fn + "   avformat_alloc_output_context2(&c, NULL, NULL, \"REC.NUT\");\n" + end},
            {"an image sequence file name",
             fn + "   avformat_alloc_output_context2(&c, NULL, NULL, \"frame-%03d.png\");\n" + end},
            {"a jpeg file name", fn + "   avformat_alloc_output_context2(&c, NULL, NULL, \"shot.jpg\");\n" + end},
            {"a rarer image2 extension",
             fn + "   avformat_alloc_output_context2(&c, NULL, NULL, \"frame-%04d.qoi\");\n" + end},
            {"a one-letter image2 extension in upper case", fn + "   o = av_guess_format(NULL, \"raw.Y\", NULL);\n" + end},
            {"a format name built at run time", fn + "   avformat_alloc_output_context2(&c, NULL, fmt, p);\n" + end},
            {"a format name through a macro",
             "#define F \"nut\"\n" + fn + "   avformat_alloc_output_context2(&c, NULL, F, p);\n" + end},
            {"a format name with an escape", fn + "   avformat_alloc_output_context2(&c, NULL, \"n\\x75t\", p);\n" + end},
            {"an AVOutputFormat passed in", fn + "   avformat_alloc_output_context2(&c, ofmt, NULL, p);\n" + end},
            {"an oformat assigned", fn + "   c->oformat = av_guess_format(NULL, p, NULL);\n" + end},
            {"an oformat in an initialiser", fn + "   AVFormatContext x = {.oformat = o};\n" + end},
            {"muxers iterated", fn + "   while ((o = av_muxer_iterate(&it))) use(o);\n" + end},
            {"the guess taken by address", fn + "   guess = &av_guess_format;\n" + end},
            {"an unclosed call", fn + "   avformat_alloc_output_context2(&c, NULL, \"nut\";\n" + end},
            {"too few arguments", fn + "   avformat_alloc_output_context2(&c, NULL);\n" + end},
            {"a guess from a MIME type only", fn + "   o = av_guess_format(NULL, NULL, \"video/x-nut\");\n" + end},
            {"a nut argv", fn + "   run({\"ffmpeg\", \"-i\", in, \"-f\", \"nut\", out});\n" + end},
            {"an image2 argv", fn + "   run({\"ffmpeg\", \"-f\", \"image2\", \"%d.png\"});\n" + end},
            {"a nut literal after a string holding //",
             fn + "   log(\"a // b\"); const char *m = \"nut\";\n" + end},
        };
        for (const auto &[what, src] : faulty)
            QVERIFY2(!muxerChoices(src).faults.isEmpty(), what);

        // the tree reading: a missing directory, a file where a directory is expected, and an
        // avoided muxer in a nested source are each a fault; a non-source file is not read
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QDir t(tmp.path());
        QVERIFY(t.mkpath(QStringLiteral("src/deep")));
        QVERIFY(writeFile(t.filePath(QStringLiteral("src/deep/rec.cpp")),
                          fn + "   avformat_alloc_output_context2(&c, NULL, \"nut\", p);\n" + end));
        QVERIFY(writeFile(t.filePath(QStringLiteral("src/notes.txt")), "avformat_alloc_output_context2(&c, NULL, \"nut\", p);\n"));
        QVERIFY(writeFile(t.filePath(QStringLiteral("agent")), "a file, not a directory\n"));
        const MuxerTreeScan fixture =
            scanForMuxerChoices(tmp.path(), {QStringLiteral("src"), QStringLiteral("agent"), QStringLiteral("gone")});
        QCOMPARE(fixture.files, 1);
        QCOMPARE(fixture.picks, QStringList{QStringLiteral("src/deep/rec.cpp: avformat_alloc_output_context2 \"nut\"")});
        QVERIFY2(fixture.faults.filter(QStringLiteral("src/deep/rec.cpp: ")).size() >= 1,
                 qPrintable(fixture.faults.join(QStringLiteral("; "))));
        QVERIFY(fixture.faults.contains(QStringLiteral("agent: not a directory")));
        QVERIFY(fixture.faults.contains(QStringLiteral("gone: not a directory")));
        QVERIFY(fixture.faults.filter(QStringLiteral("notes.txt")).isEmpty());

        const MuxerTreeScan real = scanForMuxerChoices(
            sourcePath(QString()), {QStringLiteral("src"), QStringLiteral("agent"), QStringLiteral("vendor/native")});
        QVERIFY2(real.files > 0, "no source read");
        QVERIFY2(real.faults.isEmpty(), qPrintable(real.faults.join(QStringLiteral("; "))));
        // the recorder's guess is the only muxer choice, and both default recording files are mp4
        QCOMPARE(real.picks, QStringList{QStringLiteral("src/mirror/Recorder.cpp: ") + guessed});
        QCOMPARE(real.recordingNames,
                 (QStringList{QStringLiteral("src/main.cpp: remora-rec-%1-%2.mp4"),
                              QStringLiteral("src/ui/MainWindow.cpp: /remora-rec-%1-%2.mp4")}));
    }

    // FFmpeg's VDPAU hwaccel is a backend the host decoder never selects: pin that its hardware
    // device candidates, read from remora-frame-decoder.c as the checkout carries it (not a copy),
    // never include AV_HWDEVICE_TYPE_VDPAU. Nothing is built, opened or initialised. The candidates
    // it has today stay, in order, and a missing or empty source fails rather than passing.
    void nativeFrameDecoderDeviceCandidatesExcludeVdpau() {
        // the reading finds what it looks for, so the real source's clean result means something
        const QByteArray vaapi("int open(void) {\n"
                               "   return av_hwdevice_ctx_create(&d, AV_HWDEVICE_TYPE_VAAPI, n, NULL, 0);\n"
                               "}\n");
        const DeviceCandidates fixture = decoderDeviceCandidates(vaapi + "/* never VDPAU */\n");
        QVERIFY2(fixture.faults.isEmpty(), qPrintable(fixture.faults.join(QStringLiteral("; "))));
        QCOMPARE(fixture.types, QStringList{QStringLiteral("VAAPI")});
        const QList<std::pair<const char *, QByteArray>> faulty = {
            {"unreadable", readSource(sourcePath(QStringLiteral("vendor/native/no-such-file.c")))},
            {"empty", QByteArray()},
            {"blank", QByteArray(" \n\t\n")},
            {"no device created", QByteArray("int main(void) { return 0; }\n")},
            {"a VDPAU device",
             "int d(void) {\n   return av_hwdevice_ctx_create(&d, AV_HWDEVICE_TYPE_VDPAU,\n"
             "                                 NULL, NULL, 0);\n}\n"},
            {"a VDPAU fallback after VAAPI",
             vaapi + "int f(void) { return av_hwdevice_ctx_create(&d, AV_HWDEVICE_TYPE_VDPAU, n, NULL, 0); }\n"},
            {"a derived VDPAU device",
             vaapi + "int f(void) { return av_hwdevice_ctx_create_derived(&d, AV_HWDEVICE_TYPE_VDPAU, s, 0); }\n"},
            {"a type held in a variable",
             vaapi + "int f(enum AVHWDeviceType t) { return av_hwdevice_ctx_create(&d, t, n, NULL, 0); }\n"},
            {"a type looked up by name",
             vaapi + "enum AVHWDeviceType t(void) { return av_hwdevice_find_type_by_name(\"cuda\"); }\n"},
            {"every type iterated",
             vaapi + "enum AVHWDeviceType t(enum AVHWDeviceType p) { return av_hwdevice_iterate_types(p); }\n"},
            {"VDPAU named as a string", vaapi + "static const char *n = \"Vdpau\";\n"},
            {"VDPAU's hwcontext header", "#include <libavutil/hwcontext_vdpau.h>\n" + vaapi},
            {"VDPAU after a comment", vaapi + "/* */ static const char *n = \"vdpau\";\n"},
        };
        for (const auto &[what, src] : faulty)
            QVERIFY2(!decoderDeviceCandidates(src).faults.isEmpty(), what);

        const QString path = sourcePath(QStringLiteral("vendor/native/remora-frame-decoder.c"));
        const DeviceCandidates real = decoderDeviceCandidates(readSource(path));
        QVERIFY2(real.faults.isEmpty(),
                 qPrintable(path + QStringLiteral(": ") + real.faults.join(QStringLiteral("; "))));
        QVERIFY2(!real.types.isEmpty(), qPrintable(path));
        QVERIFY2(!real.types.contains(QStringLiteral("VDPAU")),
                 qPrintable(path + QStringLiteral(" creates ") + real.types.join(QStringLiteral(", "))));
        // what it supports today, in order: the VA-API device, with no other candidate before it
        QCOMPARE(real.types.first(), QStringLiteral("VAAPI"));
    }

    // The desktop mirror's decoder never selects FFmpeg's VDPAU hwaccel either: its hardware device
    // candidates, read from src/mirror/Decoder.cpp as the checkout carries it (not a copy), never
    // include AV_HWDEVICE_TYPE_VDPAU. Nothing is built, opened or initialised. Which candidates it
    // has, and their order, are not this test's business; a missing or empty source, or one whose
    // candidates cannot be read, fails rather than passing.
    void mirrorDecoderDeviceCandidatesExcludeVdpau() {
        // a sample of the decoder's shape: the funnel, and the per-API list that calls into it
        const QByteArray funnel(
            "bool Decoder::tryHwDevice(int deviceType, const QByteArray &node) {\n"
            "    AVBufferRef *dev = nullptr;\n"
            "    if (av_hwdevice_ctx_create(&dev, AVHWDeviceType(deviceType),\n"
            "                               node.isEmpty() ? nullptr : node.constData(), nullptr, 0) < 0)\n"
            "        return false;\n"
            "    switch (deviceType) { case AV_HWDEVICE_TYPE_CUDA: f = 1; break; default: f = 2; }\n"
            "    return true;\n"
            "}\n");
        const QByteArray cuda("                if (tryHwDevice(AV_HWDEVICE_TYPE_CUDA, {})) return;\n");
        const auto list = [&cuda](const QByteArray &afterCuda) {
            return QByteArray("void Decoder::setupHw(const QString &hwdec) {\n"
                              "    for (const HwDecodeAttempt &a : attempts) {\n"
                              "        switch (a.api) {\n"
                              "            case HwDecodeApi::Cuda:\n") +
                   cuda + afterCuda +
                   "                break;\n"
                   "            case HwDecodeApi::Vaapi:\n"
                   "                if (tryHwDevice(AV_HWDEVICE_TYPE_VAAPI, a.node.toLocal8Bit())) return;\n"
                   "                break;\n"
                   "        }\n"
                   "    }\n"
                   "}\n";
        };

        // the reading finds what it looks for, so the real source's clean result means something
        const DeviceCandidates sample = mirrorDecoderDeviceCandidates(
            funnel + list({}) + "// never VDPAU\n/* tryHwDevice(AV_HWDEVICE_TYPE_VDPAU, {}); */\n");
        QVERIFY2(sample.faults.isEmpty(), qPrintable(sample.faults.join(QStringLiteral("; "))));
        QCOMPARE(sample.types, (QStringList{QStringLiteral("CUDA"), QStringLiteral("VAAPI")}));

        // the same list with the disallowed type added is rejected as a candidate, not only by name
        const DeviceCandidates added = mirrorDecoderDeviceCandidates(
            funnel + list("                if (tryHwDevice(AV_HWDEVICE_TYPE_VDPAU, {})) return;\n"));
        QVERIFY(added.types.contains(QStringLiteral("VDPAU")));
        QVERIFY2(added.faults.contains(QStringLiteral("VDPAU is a device candidate")),
                 qPrintable(added.faults.join(QStringLiteral("; "))));

        const QList<std::pair<const char *, QByteArray>> faulty = {
            {"unreadable", readSource(sourcePath(QStringLiteral("src/mirror/no-such-file.cpp")))},
            {"empty", QByteArray()},
            {"only comments", "// if (tryHwDevice(AV_HWDEVICE_TYPE_CUDA, {})) return;\n/* " + funnel + " */\n"},
            {"the funnel, never called", funnel},
            {"calls, with no funnel", list({})},
            {"a funnel that creates nothing",
             "bool Decoder::tryHwDevice(int deviceType, const QByteArray &node) {\n    return true;\n}\n" +
                 list({})},
            {"a device created from another function's type",
             funnel + list({}) +
                 "bool Decoder::other(int deviceType) {\n"
                 "    return av_hwdevice_ctx_create(&d, AVHWDeviceType(deviceType), nullptr, nullptr, 0) >= 0;\n}\n"},
            {"a type held in a variable", funnel + list("                if (tryHwDevice(t, {})) return;\n")},
            {"the funnel taken by address", funnel + list({}) + "auto p = &Decoder::tryHwDevice;\n"},
        };
        for (const auto &[what, src] : faulty)
            QVERIFY2(!mirrorDecoderDeviceCandidates(src).faults.isEmpty(), what);
        // VDPAU at a selection site in the other shapes real code takes is read as a candidate
        const QList<std::pair<const char *, QByteArray>> vdpau = {
            {"a call split over lines",
             funnel + list("                if (tryHwDevice(\n"
                           "                        AV_HWDEVICE_TYPE_VDPAU, {})) return;\n")},
            {"a call after a string holding //",
             funnel + list("                const char *u = \"a//b\"; tryHwDevice(AV_HWDEVICE_TYPE_VDPAU, {});\n")},
            {"a device created directly",
             funnel + list({}) + "void g() { av_hwdevice_ctx_create(&d, AV_HWDEVICE_TYPE_VDPAU, nullptr, nullptr, 0); }\n"},
        };
        for (const auto &[what, src] : vdpau)
            QVERIFY2(mirrorDecoderDeviceCandidates(src).faults.contains(QStringLiteral("VDPAU is a device candidate")),
                     what);

        const QString path = sourcePath(QStringLiteral("src/mirror/Decoder.cpp"));
        const QByteArray bytes = readSource(path);
        const DeviceCandidates real = mirrorDecoderDeviceCandidates(bytes);
        QVERIFY2(real.faults.isEmpty(),
                 qPrintable(path + QStringLiteral(": ") + real.faults.join(QStringLiteral("; "))));
        QVERIFY2(!real.types.isEmpty(), qPrintable(path));
        QVERIFY2(!real.types.contains(QStringLiteral("VDPAU")),
                 qPrintable(path + QStringLiteral(" selects ") + real.types.join(QStringLiteral(", "))));

        // the real source, in memory only, with one of its own selection sites repeated for VDPAU
        const QString text = QString::fromUtf8(bytes);
        const QRegularExpressionMatch site =
            QRegularExpression(QStringLiteral("\\btryHwDevice\\s*\\(\\s*AV_HWDEVICE_TYPE_(\\w+)")).match(text);
        QVERIFY2(site.hasMatch(), qPrintable(path));
        const qsizetype lineFrom = text.lastIndexOf(QLatin1Char('\n'), site.capturedStart()) + 1;
        const qsizetype lineTo = text.indexOf(QLatin1Char('\n'), site.capturedEnd()) + 1;
        QVERIFY(lineTo > 0);
        QString line = text.mid(lineFrom, lineTo - lineFrom);
        line.replace(site.capturedStart(1) - lineFrom, site.capturedLength(1), QStringLiteral("VDPAU"));
        const DeviceCandidates realAdded =
            mirrorDecoderDeviceCandidates(QString(text).insert(lineTo, line).toUtf8());
        QVERIFY2(realAdded.types.contains(QStringLiteral("VDPAU")), qPrintable(line));
        QVERIFY2(realAdded.faults.contains(QStringLiteral("VDPAU is a device candidate")),
                 qPrintable(realAdded.faults.join(QStringLiteral("; "))));
    }

    // The host decoder's get_format callback (pick_vaapi in remora-frame-decoder.c, read as the
    // checkout carries it) never accepts AV_PIX_FMT_VDPAU: it returns only AV_PIX_FMT_VAAPI or
    // AV_PIX_FMT_NONE. Nothing is built, opened or initialised.
    void nativeFrameDecoderGetFormatRefusesVdpau() {
        const QString path = sourcePath(QStringLiteral("vendor/native/remora-frame-decoder.c"));
        const QString text = QString::fromUtf8(readSource(path));
        const GetFormatReading real = frameDecoderGetFormat(text.toUtf8());
        QVERIFY2(real.faults.isEmpty(), qPrintable(path + QStringLiteral(": ") + real.faults.join(QStringLiteral("; "))));
        QCOMPARE(real.callback, QStringLiteral("pick_vaapi"));
        QCOMPARE(real.returns, (QStringList{QStringLiteral("AV_PIX_FMT_VAAPI"), QStringLiteral("AV_PIX_FMT_NONE")}));

        // a call-shaped example in a comment changes nothing
        const std::optional<QString> commented = insertedAfterLine(
            text, QStringLiteral("return AV_PIX_FMT_VAAPI;"),
            QStringLiteral("   /* if (*p == AV_PIX_FMT_VDPAU) return AV_PIX_FMT_VDPAU; */\n"
                           "   // return *p;\n"));
        QVERIFY(commented);
        const GetFormatReading clean = frameDecoderGetFormat(commented->toUtf8());
        QVERIFY2(clean.faults.isEmpty(), qPrintable(clean.faults.join(QStringLiteral("; "))));

        // the real source, in memory only, changed to let another format through
        const QList<std::pair<const char *, std::optional<QString>>> variants = {
            {"accepts VDPAU",
             insertedAfterLine(text, QStringLiteral("return AV_PIX_FMT_VAAPI;"),
                               QStringLiteral("      else if (*p == AV_PIX_FMT_VDPAU)\n         return *p;\n"))},
            {"returns VDPAU", replacedOnce(text, QStringLiteral("return AV_PIX_FMT_VAAPI;"),
                                           QStringLiteral("return AV_PIX_FMT_VDPAU;"))},
            {"falls back to the first offered format",
             replacedOnce(text, QStringLiteral("return AV_PIX_FMT_NONE;"), QStringLiteral("return fmts[0];"))},
        };
        for (const auto &[what, src] : variants) {
            QVERIFY2(src, what);
            QVERIFY2(!frameDecoderGetFormat(src->toUtf8()).faults.isEmpty(), what);
        }
        const QList<std::pair<const char *, QByteArray>> faulty = {
            {"unreadable", readSource(sourcePath(QStringLiteral("vendor/native/no-such-file.c")))},
            {"empty", QByteArray()},
            {"no callback set", "static int f(void) { return 0; }\n"},
            {"a callback with no definition", "void s(AVCodecContext *c) { c->get_format = pick; }\n"},
            {"a callback set only in a comment", "/* c->get_format = pick; */\nstatic int pick(void) { return 0; }\n"},
        };
        for (const auto &[what, src] : faulty)
            QVERIFY2(!frameDecoderGetFormat(src).faults.isEmpty(), what);
    }

    // The desktop mirror's get_format callback (pickPixelFormat in src/mirror/Decoder.cpp, read as
    // the checkout carries it) never accepts AV_PIX_FMT_VDPAU: it returns only the format held in
    // hwPixFmt_ (CUDA, D3D11 or VA-API, set in Decoder::tryHwDevice) or the first offered format not
    // flagged AV_PIX_FMT_FLAG_HWACCEL. Nothing is built, opened or initialised.
    void mirrorDecoderGetFormatRefusesVdpau() {
        const QString path = sourcePath(QStringLiteral("src/mirror/Decoder.cpp"));
        const QString text = QString::fromUtf8(readSource(path));
        const GetFormatReading real = mirrorGetFormat(text.toUtf8());
        QVERIFY2(real.faults.isEmpty(), qPrintable(path + QStringLiteral(": ") + real.faults.join(QStringLiteral("; "))));
        QCOMPARE(real.callback, QStringLiteral("pickPixelFormat"));
        QVERIFY2(!real.returns.isEmpty(), qPrintable(path));

        const QString wantLine = QStringLiteral("if (*f == want) return *f;");
        const QString skipLine = QStringLiteral("if (d && !(d->flags & AV_PIX_FMT_FLAG_HWACCEL)) break;");
        const QString cudaLine = QStringLiteral("case AV_HWDEVICE_TYPE_CUDA: hwPixFmt_ = AV_PIX_FMT_CUDA; break;");

        // a call-shaped example in a comment changes nothing
        const std::optional<QString> commented = insertedAfterLine(
            text, wantLine,
            QStringLiteral("    // if (*f == AV_PIX_FMT_VDPAU) return *f;\n"
                           "    /* hwPixFmt_ = AV_PIX_FMT_VDPAU; return fmts[0]; */\n"));
        QVERIFY(commented);
        const GetFormatReading clean = mirrorGetFormat(commented->toUtf8());
        QVERIFY2(clean.faults.isEmpty(), qPrintable(clean.faults.join(QStringLiteral("; "))));

        // the real source, in memory only, changed to let another format through
        const QList<std::pair<const char *, std::optional<QString>>> variants = {
            {"accepts VDPAU when offered",
             insertedAfterLine(text, wantLine, QStringLiteral("        if (*f == AV_PIX_FMT_VDPAU) return *f;\n"))},
            // VDPAU not named: the returns alone must catch it
            {"accepts any offered format, in braces",
             insertedAfterLine(text, wantLine, QStringLiteral("        if (*f != want) { return *f; }\n"))},
            {"holds VDPAU as its wanted format",
             insertedAfterLine(text, cudaLine,
                               QStringLiteral("        case 2: hwPixFmt_ = AV_PIX_FMT_VDPAU; break;\n"))},
            {"drops the hwaccel skip", replacedOnce(text, skipLine, QStringLiteral("if (d) break;"))},
            {"falls back to the first offered format",
             replacedOnce(text, QStringLiteral("return *sw;"), QStringLiteral("return fmts[0];"))},
            {"wants a format not from its opaque",
             replacedOnce(text, QStringLiteral("ctx_->opaque = &hwPixFmt_;"), QStringLiteral("ctx_->opaque = &other_;"))},
        };
        for (const auto &[what, src] : variants) {
            QVERIFY2(src, what);
            QVERIFY2(!mirrorGetFormat(src->toUtf8()).faults.isEmpty(), what);
        }
        const QList<std::pair<const char *, QByteArray>> faulty = {
            {"unreadable", readSource(sourcePath(QStringLiteral("src/mirror/no-such-file.cpp")))},
            {"empty", QByteArray()},
            {"no callback set", "static int f() { return 0; }\n"},
            {"a callback with no definition", "void s() { ctx_->get_format = &pick; }\n"},
        };
        for (const auto &[what, src] : faulty)
            QVERIFY2(!mirrorGetFormat(src).faults.isEmpty(), what);
    }

    // Remora never uses the Qt Multimedia types a reported (unverified) CVE-2026-118968 names for
    // crafted WAV input: QSoundEffect, QAudioDecoder, QAudioEngine, QSpatialSound, QAmbientSound.
    // Every file under src/ as the checkout carries it is read, comments dropped; one that names
    // any of them, or a tree too small to be the real one, fails. Nothing is played or decoded.
    void srcNeverUsesQtMultimediaWavTypes() {
        // the reading finds what it looks for, so the real tree's clean result means something
        for (const QString &t : kWavAudioTypes) {
            const QString h = t.toLower() + QStringLiteral(".h");
            const QList<QString> uses = {
                QStringLiteral("#include <%1>\n").arg(t),
                QStringLiteral("#include <QtMultimedia/%1>\n").arg(h),
                QStringLiteral("#include \"%1\"\n").arg(h),
                QStringLiteral("    %1 fx;\n").arg(t),
                QStringLiteral("auto *p = new %1(this);\n").arg(t),
                QStringLiteral("std::unique_ptr<%1> p_;\n").arg(t),
                QStringLiteral("connect(a, &%1::finished, this, f);\n").arg(t),
                QStringLiteral("const char *u = \"a//b\"; %1 fx;\n").arg(t),
                QStringLiteral("/* */ %1 fx; // after a comment\n").arg(t),
            };
            for (const QString &use : uses)
                QVERIFY2(wavAudioTypesIn(use) == QStringList{t}, qPrintable(use));
            // what is not a use: a comment, or a longer identifier that only contains the name
            const QList<QString> clean = {
                QStringLiteral("// %1 fx;\n").arg(t),
                QStringLiteral("/* %1\n   fx; */ int x;\n").arg(t),
                QStringLiteral("int %1Count = 0;\n").arg(t),
                QStringLiteral("My%1 fx;\n").arg(t),
                QStringLiteral("Q_%1 fx;\n").arg(t),
                QStringLiteral("#include \"my%1\"\n").arg(h),
                QStringLiteral("#include <%1pp>\n").arg(h),
            };
            for (const QString &c : clean)
                QVERIFY2(wavAudioTypesIn(c).isEmpty(), qPrintable(c));
        }
        // what remora_mirror does use is not one of them
        QVERIFY(wavAudioTypesIn(QStringLiteral("#include <QAudioSink>\nQAudioSink *s; QMediaDevices d;\n"))
                    .isEmpty());
        // several in one text are each reported
        QCOMPARE(wavAudioTypesIn(QStringLiteral("QSpatialSound a; QAudioEngine e;\nQAmbientSound b;\n")),
                 (QStringList{QStringLiteral("QSpatialSound"), QStringLiteral("QAudioEngine"),
                              QStringLiteral("QAmbientSound")}));

        // a missing src/, or a file where it should be, yields no files, which the guard below fails
        QVERIFY(scanTreeForWavAudioTypes(sourcePath(QStringLiteral("src/no-such-dir"))).files.isEmpty());
        QVERIFY(scanTreeForWavAudioTypes(sourcePath(QStringLiteral("CMakeLists.txt"))).files.isEmpty());

        const QString root = sourcePath(QStringLiteral("src"));
        const TreeScan real = scanTreeForWavAudioTypes(root);
        // the real tree, not an empty or stray one: many files, and the ones known to be there,
        // read in full (the mirror's audio player is seen using the sink it does use)
        QVERIFY2(real.files.size() >= 100,
                 qPrintable(root + QStringLiteral(": only %1 files").arg(real.files.size())));
        for (const char *known : {"main.cpp", "core/Builders.cpp", "mirror/AudioPlayer.h", "mirror/AudioPlayer.cpp"})
            QVERIFY2(real.files.contains(QLatin1String(known)), qPrintable(root + QStringLiteral(" lacks ") + known));
        QVERIFY2(withoutComments(real.text.value(QStringLiteral("mirror/AudioPlayer.h")))
                     .contains(QRegularExpression(QStringLiteral("\\bQAudioSink\\b"))),
                 qPrintable(root + QStringLiteral("/mirror/AudioPlayer.h was not read")));
        QVERIFY2(real.unreadable.isEmpty(),
                 qPrintable(QStringLiteral("unreadable: ") + real.unreadable.join(QStringLiteral(", "))));
        QVERIFY2(real.hits.isEmpty(), qPrintable(root + QStringLiteral(": ") + real.hits.join(QStringLiteral("; "))));

        // the real tree, in memory only, with one of the types added to a real file, is flagged
        for (const QString &t : kWavAudioTypes) {
            const QString added = real.text.value(QStringLiteral("mirror/AudioPlayer.cpp")) +
                                  QStringLiteral("\nstatic %1 *unused = nullptr;\n").arg(t);
            QVERIFY2(wavAudioTypesIn(added) == QStringList{t}, qPrintable(t));
        }
    }

    // Whatever a profile's video_codec says, the argv Remora builds for the encoder names a codec
    // the gate accepts: a bad setting must not become an encoder that refuses to start.
    void hostEncoderArgvCodecPassesTheGate() {
        for (const char *vc : {"h264", "h265", "av1", "ffv1_vulkan", ""}) {
            ResolvedConfig c;
            c.hostEncode = true;
            c.videoCodec = QString::fromLatin1(vc);
            const QStringList a = buildHostEncoderArgv(c);
            const qsizetype i = a.indexOf(QStringLiteral("--codec"));
            QVERIFY2(i >= 0 && i + 1 < a.size(), vc);
            QVERIFY2(remora_encoder_name_allowed(a.at(i + 1).toUtf8().constData()), vc);
        }
    }
};

QTEST_MAIN(TestPrereqs)
#include "test_prereqs.moc"
