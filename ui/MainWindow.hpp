#pragma once

#include "BTermConnection.hpp"
#include "DeviceScanner.hpp"

#include <QMainWindow>
#include <QPointer>

class QTreeWidget;
class QTreeWidgetItem;
class QPlainTextEdit;
class QLabel;
class QAction;
class QPushButton;
class QMenu;
class QMessageBox;
class TerminalWidget;
class LoginDialog;
class SendFileDialog;

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget *parent = nullptr);

protected:
    void closeEvent(QCloseEvent *event) override;
    // Dropping a file on the terminal is the shortest path to sending it.
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;

private:
    void buildUi();
    void buildActions();

    void startScan();
    void connectToSelected();
    void connectByAddress();
    void disconnectSession();
    void sendFile(const QString &localPath = QString());
    void onDeviceChanged(const DiscoveredDevice &device);
    void onConnectionState(BTermConnection::State state, const QString &detail);
    void askForCredentials();
    void onLoginFinished(LoginDialog *dialog, int result);
    void onHostKeyChanged(const QString &remembered, const QString &presented);
    void onPairingConfirmation(const QString &code);
    void forgetSelectedIdentity();
    void closeSessionDialogs();
    void appendLog(const QString &text);
    void writeNotice(const QString &text);
    void updateActions();

    QTreeWidgetItem *itemFor(const QBluetoothAddress &address) const;
    DiscoveredDevice selectedDevice(bool *ok) const;

    DeviceScanner   *m_scanner = nullptr;
    BTermConnection *m_connection = nullptr;

    TerminalWidget *m_terminal = nullptr;
    QTreeWidget    *m_deviceList = nullptr;
    QPlainTextEdit *m_log = nullptr;
    QLabel         *m_statusLabel = nullptr;
    QLabel         *m_sizeLabel = nullptr;
    QLabel         *m_adapterLabel = nullptr;

    QAction *m_scanAction = nullptr;
    QAction *m_connectAction = nullptr;
    QAction *m_disconnectAction = nullptr;
    QAction *m_addressAction = nullptr;
    QAction *m_probeAllAction = nullptr;
    QAction *m_sendFileAction = nullptr;
    QAction *m_forgetAction = nullptr;
    QMenu   *m_viewMenu = nullptr;

    // Dialogs are opened with open(), never exec(): a nested event loop
    // inside a socket handler lets frames be processed re-entrantly.
    QPointer<LoginDialog>    m_loginDialog;
    QPointer<QMessageBox>    m_pairingBox;
    QPointer<SendFileDialog> m_sendFileDialog;

    QString m_pendingUser;
    QString m_lastAuthError;
};
