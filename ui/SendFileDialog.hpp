#pragma once

// Pick a local file, say where it should land on the box, watch it go.
//
// Modeless on purpose: the shell stays usable while a big file crawls across
// the link, which is the whole point of multiplexing the transfer onto the
// session instead of opening a second one.

#include <QDialog>

class QCheckBox;
class QDialogButtonBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class BTermConnection;
class FileTransfer;

class SendFileDialog : public QDialog
{
    Q_OBJECT

public:
    SendFileDialog(BTermConnection *connection, QWidget *parent = nullptr);

    void setLocalFile(const QString &path);

protected:
    // Closing the window mid-transfer must tell the box, not just vanish.
    void closeEvent(QCloseEvent *event) override;

signals:
    // Mirrored into the terminal and the log dock by the main window.
    void notice(const QString &text);

private:
    void browse();
    void sendOrCancel();
    void updateReadiness();
    void showProgress(qint64 confirmed, qint64 total, double bytesPerSecond);

    FileTransfer *m_transfer = nullptr;

    QLineEdit    *m_localEdit = nullptr;
    QLineEdit    *m_remoteEdit = nullptr;
    QCheckBox    *m_overwrite = nullptr;
    QProgressBar *m_progress = nullptr;
    QLabel       *m_status = nullptr;
    QPushButton  *m_sendButton = nullptr;
    QPushButton  *m_closeButton = nullptr;
};
