#pragma once
#include <QObject>
#include <QString>

// The Windows desk's clipboard for phone sessions (bd remora-cwgw.5), the counterpart of the Linux
// agent's DeskClipboard: what the phone copies becomes the desk's, and what the desk copies goes to
// every phone in a session. A message-only window owns the text Remora sets (Windows refuses
// clipboard data with no owning window) and is told of every change.

namespace remora::hostagent::win {

class WinClipboard : public QObject {
    Q_OBJECT
public:
    explicit WinClipboard(QObject *parent = nullptr);
    ~WinClipboard() override;

    void set(const QString &text);

signals:
    // The desk's clipboard holds new text, not text a phone just set.
    void changed(const QString &text);

private:
    void onUpdate();
    static qintptr __stdcall windowProc(void *hwnd, unsigned msg, quintptr wp, qintptr lp);

    void *hwnd_ = nullptr;
    QString ours_;  // the text last set from a phone, so its change is not echoed back
};

}  // namespace remora::hostagent::win
