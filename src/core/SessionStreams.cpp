#include "SessionStreams.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <optional>

namespace remora::sessionaudio {

namespace {

qint64 number(const QJsonValue &v) { return v.toVariant().toLongLong(); }

// pactl writes client IDs as both JSON numbers and decimal strings.
std::optional<qint64> clientId(const QJsonValue &value) {
    if (value.isDouble()) {
        const qint64 id = value.toInteger();
        if (id != 0 || value.toDouble() == 0) return id;
    } else if (value.isString()) {
        static const QRegularExpression decimal(QStringLiteral("\\A[+-]?[0-9]+\\z"));
        const QString str = value.toString();
        if (decimal.match(str).hasMatch()) {
            bool ok = false;
            const qint64 id = str.toLongLong(&ok, 10);
            if (ok) return id;
        }
    }
    return std::nullopt;
}

}  // namespace

QHash<qint64, int> clientProcesses(const QByteArray &clientsJson) {
    QHash<qint64, int> out;
    for (const QJsonValue &v : QJsonDocument::fromJson(clientsJson).array()) {
        const QJsonObject client = v.toObject();
        const QJsonObject props = client.value(QStringLiteral("properties")).toObject();
        int pid = int(number(props.value(QStringLiteral("pipewire.sec.pid"))));
        if (pid <= 0) pid = int(number(props.value(QStringLiteral("application.process.id"))));
        const auto index = clientId(client.value(QStringLiteral("index")));
        if (pid > 0 && index) out.insert(*index, pid);
    }
    return out;
}

int streamProcess(const QJsonObject &sinkInput, const QHash<qint64, int> &clients) {
    const QJsonObject props = sinkInput.value(QStringLiteral("properties")).toObject();
    const int pid = int(number(props.value(QStringLiteral("application.process.id"))));
    if (pid > 0) return pid;
    const auto client = clientId(sinkInput.value(QStringLiteral("client")));
    return client ? clients.value(*client, 0) : 0;
}

}  // namespace remora::sessionaudio
