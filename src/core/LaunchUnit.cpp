#include "LaunchUnit.h"

#include <QList>

namespace remora::launchunit {

namespace {

int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// systemd's unit name escaping undone: \xNN, exactly two hex digits, is that byte. Integer
// parsing is not the check: it takes a sign or a space, and \x+4 is no escape.
QString unescape(const QString &s) {
    QByteArray out;
    const QByteArray in = s.toUtf8();
    for (qsizetype i = 0; i < in.size(); ++i) {
        if (in[i] == '\\' && i + 3 < in.size() && in[i + 1] == 'x') {
            const int high = hexDigit(in[i + 2]);
            const int low = hexDigit(in[i + 3]);
            if (high >= 0 && low >= 0) {
                out.append(char(high * 16 + low));
                i += 3;
                continue;
            }
        }
        out.append(in[i]);
    }
    return QString::fromUtf8(out);
}

}  // namespace

QString launchedApp(const QByteArray &procCgroup) {
    // cgroup v2: the line "0::<path>"; the unit is the path's last component.
    QString path;
    for (const QByteArray &line : procCgroup.split('\n'))
        if (line.startsWith("0::")) path = QString::fromUtf8(line.mid(3)).trimmed();
    const QString unit = path.section(QLatin1Char('/'), -1);
    if (!unit.startsWith(QLatin1String("app-"))) return {};
    QString stem;
    if (unit.endsWith(QLatin1String(".service"))) {
        stem = unit.mid(4, unit.size() - 4 - 8);
        const qsizetype at = stem.indexOf(QLatin1Char('@'));
        if (at >= 0) stem.truncate(at);
    } else if (unit.endsWith(QLatin1String(".scope"))) {
        stem = unit.mid(4, unit.size() - 4 - 6);
        const qsizetype dash = stem.lastIndexOf(QLatin1Char('-'));  // before the random part
        if (dash <= 0) return {};
        stem.truncate(dash);
    } else {
        return {};
    }
    // The id is the last part: a launcher's name, if any, comes before it.
    return unescape(stem.section(QLatin1Char('-'), -1));
}

}  // namespace remora::launchunit
