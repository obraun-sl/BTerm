#include "SendFileDialog.hpp"

#include "BTermConnection.hpp"
#include "FileTransfer.hpp"

#include <QCheckBox>
#include <QCloseEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>

namespace {

QString humanSize(qint64 bytes)
{
    if (bytes >= 1024 * 1024)
        return SendFileDialog::tr("%1 MB").arg(double(bytes) / (1024 * 1024), 0, 'f', 1);
    if (bytes >= 1024)
        return SendFileDialog::tr("%1 kB").arg(double(bytes) / 1024, 0, 'f', 1);
    return SendFileDialog::tr("%1 B").arg(bytes);
}

} // namespace

SendFileDialog::SendFileDialog(BTermConnection *connection, QWidget *parent)
    : QDialog(parent), m_transfer(new FileTransfer(connection, this))
{
    setWindowTitle(tr("Send a file to %1").arg(connection->peerName()));
    setMinimumWidth(520);

    m_localEdit = new QLineEdit(this);
    m_localEdit->setPlaceholderText(tr("File on this computer"));
    auto *browseButton = new QPushButton(tr("Browse..."), this);

    auto *localRow = new QHBoxLayout;
    localRow->addWidget(m_localEdit, 1);
    localRow->addWidget(browseButton);

    m_remoteEdit = new QLineEdit(QStringLiteral("~/"), this);
    m_remoteEdit->setToolTip(tr("A directory (the file keeps its name) or a full path.\n"
                                "Relative paths and ~ are resolved against the home directory\n"
                                "of the account you signed in with."));

    m_overwrite = new QCheckBox(tr("Replace the file if it already exists"), this);
    m_overwrite->setChecked(true);

    auto *form = new QFormLayout;
    form->addRow(tr("Local file:"), localRow);
    form->addRow(tr("On the box:"), m_remoteEdit);
    form->addRow(QString(), m_overwrite);

    m_progress = new QProgressBar(this);
    m_progress->setRange(0, 100);
    m_progress->setValue(0);
    m_progress->setVisible(false);

    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    m_status->setTextFormat(Qt::PlainText); // paths and messages come from the box

    m_sendButton = new QPushButton(tr("Send"), this);
    m_sendButton->setDefault(true);
    m_closeButton = new QPushButton(tr("Close"), this);

    auto *buttons = new QHBoxLayout;
    buttons->addStretch(1);
    buttons->addWidget(m_sendButton);
    buttons->addWidget(m_closeButton);

    auto *layout = new QVBoxLayout(this);
    layout->addLayout(form);
    layout->addWidget(m_progress);
    layout->addWidget(m_status);
    layout->addLayout(buttons);

    connect(browseButton, &QPushButton::clicked, this, &SendFileDialog::browse);
    connect(m_sendButton, &QPushButton::clicked, this, &SendFileDialog::sendOrCancel);
    connect(m_closeButton, &QPushButton::clicked, this, &QDialog::close);
    connect(m_localEdit, &QLineEdit::textChanged, this, [this]() { updateReadiness(); });

    connect(m_transfer, &FileTransfer::accepted, this, [this](const QString &path) {
        m_status->setText(tr("Sending to %1...").arg(path));
        emit notice(tr("Sending %1 to %2").arg(QFileInfo(m_localEdit->text()).fileName(), path));
    });
    connect(m_transfer, &FileTransfer::progress, this, &SendFileDialog::showProgress);
    connect(m_transfer, &FileTransfer::finished, this, [this](bool ok, const QString &message) {
        m_progress->setVisible(false);
        m_sendButton->setText(tr("Send"));
        m_closeButton->setEnabled(true);
        updateReadiness();
        if (ok) {
            m_status->setText(tr("Sent to %1.").arg(message));
            emit notice(tr("File sent to %1").arg(message));
        } else {
            m_status->setText(message);
            emit notice(tr("Transfer failed: %1").arg(message));
        }
    });

    // A dead session must not leave a dialog that pretends it can still send.
    connect(connection, &BTermConnection::stateChanged, this,
            [this](BTermConnection::State, const QString &) { updateReadiness(); });

    updateReadiness();
}

void SendFileDialog::setLocalFile(const QString &path)
{
    m_localEdit->setText(path);
}

void SendFileDialog::closeEvent(QCloseEvent *event)
{
    if (m_transfer->active())
        m_transfer->cancel(tr("Cancelled: the transfer window was closed"));
    QDialog::closeEvent(event);
}

void SendFileDialog::browse()
{
    const QString path = QFileDialog::getOpenFileName(this, tr("File to send"),
                                                      m_localEdit->text());
    if (!path.isEmpty())
        m_localEdit->setText(path);
}

void SendFileDialog::sendOrCancel()
{
    if (m_transfer->active()) {
        m_transfer->cancel();
        return;
    }

    QString error;
    if (!m_transfer->start(m_localEdit->text(), m_remoteEdit->text(), m_overwrite->isChecked(),
                           &error)) {
        m_status->setText(error);
        return;
    }

    const qint64 size = QFileInfo(m_localEdit->text()).size();
    m_status->setText(tr("Waiting for the box to accept %1...").arg(humanSize(size)));
    m_progress->setValue(0);
    m_progress->setVisible(true);
    m_sendButton->setText(tr("Cancel"));
    m_closeButton->setEnabled(false);
}

void SendFileDialog::showProgress(qint64 confirmed, qint64 total, double bytesPerSecond)
{
    const double fraction = total > 0 ? double(confirmed) / double(total) : 1.0;
    m_progress->setValue(qBound(0, int(fraction * 100.0), 100));

    QString eta;
    if (bytesPerSecond > 1.0 && confirmed < total) {
        const qint64 seconds = qint64(double(total - confirmed) / bytesPerSecond);
        eta = seconds >= 60 ? tr(", %1 min %2 s left").arg(seconds / 60).arg(seconds % 60)
                            : tr(", %1 s left").arg(seconds);
    }
    m_status->setText(tr("%1 of %2 at %3/s%4")
                          .arg(humanSize(confirmed), humanSize(total),
                               humanSize(qint64(bytesPerSecond)), eta));
}

void SendFileDialog::updateReadiness()
{
    if (m_transfer->active()) {
        m_sendButton->setEnabled(true); // it is the Cancel button now
        return;
    }
    const QFileInfo info(m_localEdit->text());
    m_sendButton->setEnabled(info.exists() && info.isFile());
}
