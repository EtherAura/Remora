#include "PhonePage.h"

#include <QApplication>
#include <QClipboard>
#include <QCoreApplication>
#include <QDateTime>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QImage>
#include <QPainter>
#include <QPixmap>
#include <QPushButton>
#include <QTcpSocket>
#include <QTimer>
#include <QVBoxLayout>

#include "core/QrCode.h"
#include "engine/Engine.h"
#include "engine/Link.h"

namespace remora {

namespace {
constexpr qint64 kCodeLifetimeMs = 10 * 60 * 1000;  // engine/Link.cpp's pairing lifetime

bool linkServing() {
    QTcpSocket probe;
    probe.connectToHost(QHostAddress::LocalHost, link::kDefaultPort);
    return probe.waitForConnected(300);
}

// The QR code at 8 pixels a module inside a 2-module quiet zone: the picture `qrencode -s 8 -m 2`
// drew before Remora drew its own (core/QrCode), at the same level M.
QPixmap qrFor(const QString &text) {
    const QList<QList<bool>> modules = qr::encode(text.toUtf8());
    if (modules.isEmpty()) return {};
    constexpr int kScale = 8, kMargin = 2;
    const int side = int(modules.size() + 2 * kMargin) * kScale;
    QImage img(side, side, QImage::Format_Grayscale8);
    img.fill(Qt::white);
    QPainter p(&img);
    for (int y = 0; y < modules.size(); ++y)
        for (int x = 0; x < modules.size(); ++x)
            if (modules[y][x])
                p.fillRect((x + kMargin) * kScale, (y + kMargin) * kScale, kScale, kScale, Qt::black);
    p.end();
    return QPixmap::fromImage(img);
}
}  // namespace

PhonePage::PhonePage(QWidget *parent) : QWidget(parent) {
    auto *col = new QVBoxLayout(this);
    col->setContentsMargins(0, 0, 0, 0);

    auto *pair = new QGroupBox(QStringLiteral("Pair a phone"));
    auto *pv = new QVBoxLayout(pair);
    auto *intro = new QLabel(QStringLiteral(
        "Scan the code with the Remora phone app, or with the phone's camera. A code works once, "
        "for ten minutes; a paired phone can then open this computer's apps and every running "
        "profile's Android."));
    intro->setWordWrap(true);
    pv->addWidget(intro);
    qr_ = new QLabel();
    qr_->setAlignment(Qt::AlignCenter);
    qr_->setMinimumHeight(120);
    qr_->setText(QStringLiteral("Press New code to pair a phone."));
    pv->addWidget(qr_);
    auto *uriRow = new QHBoxLayout();
    uri_ = new QLineEdit();
    uri_->setReadOnly(true);
    uri_->setPlaceholderText(QStringLiteral("No code yet"));
    copy_ = new QPushButton(QIcon::fromTheme(QStringLiteral("edit-copy")), QStringLiteral("Copy"));
    copy_->setEnabled(false);
    connect(copy_, &QPushButton::clicked, this,
            [this] { QApplication::clipboard()->setText(uri_->text()); });
    uriRow->addWidget(uri_, 1);
    uriRow->addWidget(copy_);
    pv->addLayout(uriRow);
    auto *codeRow = new QHBoxLayout();
    auto *newCode = new QPushButton(QIcon::fromTheme(QStringLiteral("view-refresh")),
                                    QStringLiteral("New code"));
    connect(newCode, &QPushButton::clicked, this, &PhonePage::newCode);
    expiry_ = new QLabel();
    codeRow->addWidget(newCode);
    codeRow->addWidget(expiry_, 1);
    pv->addLayout(codeRow);
    col->addWidget(pair);

    auto *serve = new QGroupBox(QStringLiteral("Link"));
    auto *sv = new QHBoxLayout(serve);
    linkState_ = new QLabel();
    linkState_->setWordWrap(true);
    startLink_ = new QPushButton(QIcon::fromTheme(QStringLiteral("media-playback-start")),
                                 QStringLiteral("Start"));
#ifdef Q_OS_WIN
    startLink_->setToolTip(QStringLiteral("Run `remora link serve` in the background, until you "
                                          "sign out of Windows."));
#else
    startLink_->setToolTip(QStringLiteral("Run `remora link serve` in the background. "
                                          "remora-link.service keeps it running with the session."));
#endif
    connect(startLink_, &QPushButton::clicked, this, &PhonePage::startLink);
    sv->addWidget(linkState_, 1);
    sv->addWidget(startLink_);
    col->addWidget(serve);

    auto *paired = new QGroupBox(QStringLiteral("Paired phones"));
    auto *dv = new QVBoxLayout(paired);
    devices_ = new QListWidget();
    devices_->setMinimumHeight(80);
    dv->addWidget(devices_);
    forget_ = new QPushButton(QIcon::fromTheme(QStringLiteral("edit-delete")), QStringLiteral("Forget"));
    forget_->setEnabled(false);
    connect(devices_, &QListWidget::currentRowChanged, this,
            [this](int row) { forget_->setEnabled(row >= 0); });
    connect(forget_, &QPushButton::clicked, this, &PhonePage::forgetSelected);
    auto *fr = new QHBoxLayout();
    fr->addWidget(forget_);
    fr->addStretch(1);
    dv->addLayout(fr);
    col->addWidget(paired);

    countdown_ = new QTimer(this);
    countdown_->setInterval(1000);
    connect(countdown_, &QTimer::timeout, this, &PhonePage::tick);
}

void PhonePage::refresh() {
    const bool serving = linkServing();
    linkState_->setText(serving
                            ? QStringLiteral("Letting paired phones in on port %1.").arg(link::kDefaultPort)
                            : QStringLiteral("Not running: phones cannot reach this computer until "
                                             "it is."));
    startLink_->setVisible(!serving);
    devices_->clear();
    for (const link::Device &d : link::pairedDevices()) {
        auto *item = new QListWidgetItem(
            QStringLiteral("%1   —   paired %2")
                .arg(d.name, QDateTime::fromMSecsSinceEpoch(d.pairedAtMs).toString(
                                 QStringLiteral("yyyy-MM-dd hh:mm"))),
            devices_);
        item->setData(Qt::UserRole, d.name);
        item->setToolTip(QStringLiteral("Certificate %1").arg(d.fingerprint));
    }
    if (devices_->count() == 0) {
        // Not selectable: selecting it enabled Forget, with nothing to forget.
        auto *none = new QListWidgetItem(QStringLiteral("No phone is paired yet."), devices_);
        none->setFlags(Qt::NoItemFlags);
    }
    forget_->setEnabled(false);
}

void PhonePage::newCode() {
    QString why;
    const auto uri = link::beginPairing(link::kDefaultPort, &why);
    if (!uri) {
        qr_->setText(why);
        return;
    }
    uri_->setText(*uri);
    copy_->setEnabled(true);
    const QPixmap pm = qrFor(*uri);
    if (pm.isNull()) qr_->setText(QStringLiteral("This link is too long for a QR code: copy it."));
    else qr_->setPixmap(pm);
    expiresAtMs_ = QDateTime::currentMSecsSinceEpoch() + kCodeLifetimeMs;
    countdown_->start();
    tick();
    refresh();
}

void PhonePage::tick() {
    const qint64 left = expiresAtMs_ - QDateTime::currentMSecsSinceEpoch();
    if (left <= 0) {
        countdown_->stop();
        qr_->clear();
        uri_->clear();
        copy_->setEnabled(false);
        expiry_->setText(QStringLiteral("That code has expired."));
        return;
    }
    expiry_->setText(QStringLiteral("Valid for %1:%2 more.")
                         .arg(left / 60000)
                         .arg((left / 1000) % 60, 2, 10, QLatin1Char('0')));
}

void PhonePage::startLink() {
    RealSpawner sp;
    sp.spawnDetached({QCoreApplication::applicationFilePath(), QStringLiteral("link"),
                      QStringLiteral("serve")},
                     {});
    // It takes a moment to make its identity the first time and start listening.
    QTimer::singleShot(1500, this, &PhonePage::refresh);
}

void PhonePage::forgetSelected() {
    const QListWidgetItem *item = devices_->currentItem();
    if (!item || !item->data(Qt::UserRole).isValid()) return;
    link::forgetDevice(item->data(Qt::UserRole).toString());
    refresh();
}

}  // namespace remora
