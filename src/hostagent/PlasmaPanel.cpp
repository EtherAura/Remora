#include "PlasmaPanel.h"

#include <QDBusInterface>
#include <QDBusReply>

#include <optional>

namespace remora::hostagent {

namespace {

constexpr char kMark[] = "remoraHostAgentPanel";

// plasmashell's desktop scripting (the same as `plasma-interactiveconsole`): what the script
// prints comes back as the reply.
std::optional<QString> evaluate(const QString &script, QString *error) {
    QDBusInterface shell(QStringLiteral("org.kde.plasmashell"), QStringLiteral("/PlasmaShell"),
                         QStringLiteral("org.kde.PlasmaShell"));
    const QDBusReply<QString> reply = shell.call(QStringLiteral("evaluateScript"), script);
    if (!reply.isValid()) {
        if (error)
            *error = QStringLiteral("plasmashell is not answering (%1)").arg(reply.error().message());
        return std::nullopt;
    }
    return reply.value().trimmed();
}

// The screen whose geometry is `g`, by plasmashell's numbering, into `screen`. Plasma rounds a
// fractionally scaled output's logical size down where KWin rounds it up (1080x2400 at 2.625:
// 411x914 and 412x915), so a side may be a pixel short.
QString findScreen(QRect g) {
    return QStringLiteral(
               "var screen = -1;\n"
               "for (var i = 0; i < screenCount; ++i) {\n"
               "  var s = screenGeometry(i);\n"
               "  if (s.x == %1 && s.y == %2 && Math.abs(s.width - %3) <= 1 &&\n"
               "      Math.abs(s.height - %4) <= 1) screen = i;\n"
               "}\n")
        .arg(g.x())
        .arg(g.y())
        .arg(g.width())
        .arg(g.height());
}

}  // namespace

PlasmaPanel::~PlasmaPanel() { remove(); }

bool PlasmaPanel::showOn(QRect geometry, QString *error) {
    if (shown() && geometry == geometry_) return true;
    QString script = findScreen(geometry) +
                     QStringLiteral("if (screen < 0) { print('no screen'); } else {\n");
    if (shown()) {
        script += QStringLiteral("  var p = panelById(%1);\n"
                                 "  if (p) { p.screen = screen; print(p.id); } else print('gone');\n")
                      .arg(id_);
    } else {
        // Plasma's default panel, flush with the edge: a phone's screen has no room to spare.
        script += QStringLiteral(
                      "  var p = new Panel('org.kde.panel');\n"
                      "  p.screen = screen;\n"
                      "  p.location = 'bottom';\n"
                      "  p.floating = false;\n"
                      "  p.writeConfig('%1', 'true');\n"
                      "  ['org.kde.plasma.kickoff', 'org.kde.plasma.icontasks',\n"
                      "   'org.kde.plasma.marginsseparator', 'org.kde.plasma.systemtray',\n"
                      "   'org.kde.plasma.digitalclock'].forEach(function (w) { p.addWidget(w); });\n"
                      "  print(p.id);\n")
                      .arg(QLatin1String(kMark));
    }
    script += QStringLiteral("}\n");
    const auto out = evaluate(script, error);
    if (!out) return false;
    bool ok = false;
    const int id = out->toInt(&ok);
    if (!ok) {
        if (*out == QLatin1String("gone")) {  // removed at the desk: make another
            id_ = -1;
            return showOn(geometry, error);
        }
        *error = *out == QLatin1String("no screen")
                     ? QStringLiteral("Plasma has no screen at %1,%2 %3x%4")
                           .arg(geometry.x()).arg(geometry.y())
                           .arg(geometry.width()).arg(geometry.height())
                     : QStringLiteral("plasmashell could not make a panel: %1").arg(*out);
        return false;
    }
    id_ = id;
    geometry_ = geometry;
    return true;
}

void PlasmaPanel::remove() {
    if (!shown()) return;
    QString error;
    if (!evaluate(QStringLiteral("var p = panelById(%1); if (p) p.remove();").arg(id_), &error))
        qWarning("host agent: the session's panel stays: %s", qUtf8Printable(error));
    id_ = -1;
    geometry_ = {};
}

void PlasmaPanel::removeLeftovers() {
    const QString script =
        QStringLiteral("var n = 0;\n"
                       "panels().forEach(function (p) {\n"
                       "  if (p.readConfig('%1', '') == 'true') { p.remove(); ++n; }\n"
                       "});\n"
                       "print(n);\n")
            .arg(QLatin1String(kMark));
    if (const auto out = evaluate(script, nullptr); out && out->toInt() > 0)
        qInfo("host agent: removed %s panel(s) left on the desk", qUtf8Printable(*out));
}

}  // namespace remora::hostagent
