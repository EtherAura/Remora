#include "SessionStreams.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <limits>
#include <optional>

namespace remora::sessionaudio {

namespace {

// pactl writes IDs as both JSON numbers and decimal strings.
std::optional<qint64> decimalInteger(const QJsonValue &value) {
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

std::optional<qint64> clientId(const QJsonValue &value) {
    return decimalInteger(value);
}

std::optional<int> processId(const QJsonValue &value) {
    const auto pid = decimalInteger(value);
    if (!pid || *pid < 1 || *pid > std::numeric_limits<int>::max()) return std::nullopt;
    return static_cast<int>(*pid);
}

}  // namespace

QHash<qint64, int> clientProcesses(const QByteArray &clientsJson) {
    QHash<qint64, int> out;
    for (const QJsonValue &v : QJsonDocument::fromJson(clientsJson).array()) {
        const QJsonObject client = v.toObject();
        const QJsonObject props = client.value(QStringLiteral("properties")).toObject();
        auto pid = processId(props.value(QStringLiteral("pipewire.sec.pid")));
        if (!pid) pid = processId(props.value(QStringLiteral("application.process.id")));
        const auto index = clientId(client.value(QStringLiteral("index")));
        if (pid && index) out.insert(*index, *pid);
    }
    return out;
}

int streamProcess(const QJsonObject &sinkInput, const QHash<qint64, int> &clients) {
    const QJsonObject props = sinkInput.value(QStringLiteral("properties")).toObject();
    const auto pid = processId(props.value(QStringLiteral("application.process.id")));
    if (pid) return *pid;
    const auto client = clientId(sinkInput.value(QStringLiteral("client")));
    return client ? clients.value(*client, 0) : 0;
}

}  // namespace remora::sessionaudio
