#pragma once
#include <QString>

// A Windows app's id as list-apps carries it: the Apps folder item's parsing name, made safe for
// a listing line. Lines split on their last double space (" - Name  id"), and a parsing name can
// hold spaces ("C:\Program Files\…"), so spaces and the escape character itself are
// percent-escaped. Pure, so the suites check it on every platform.

namespace remora::hostagent::win {

inline QString appIdFromParsingName(const QString &parsingName) {
    QString id = parsingName;
    id.replace(QLatin1Char('%'), QLatin1String("%25"));
    id.replace(QLatin1Char(' '), QLatin1String("%20"));
    return id;
}

inline QString parsingNameFromAppId(const QString &id) {
    QString name;
    name.reserve(id.size());
    for (qsizetype i = 0; i < id.size(); ++i) {
        const QStringView next = QStringView(id).mid(i + 1, 2);
        if (id[i] == QLatin1Char('%') && next == u"20") {
            name += QLatin1Char(' ');
            i += 2;
        } else if (id[i] == QLatin1Char('%') && next == u"25") {
            name += QLatin1Char('%');
            i += 2;
        } else {
            name += id[i];
        }
    }
    return name;
}

}  // namespace remora::hostagent::win
