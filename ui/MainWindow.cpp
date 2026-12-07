#include "MainWindow.hpp"

#include "LoginDialog.hpp"
#include "SendFileDialog.hpp"
#include "terminal/TerminalWidget.hpp"

#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QDockWidget>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QSettings>
#include <QPushButton>
#include <QStatusBar>
#include <QTime>
#include <QTimer>
#include <QToolBar>
#include <QUrl>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace {

// Device names come over the air and reasons come from the box: neither may
// carry terminal escapes, control characters or bidi overrides into the UI.
QString printable(const QString &text, int limit = 400)
{
    QString out = text.left(limit);
    for (QChar &c : out) {
        const ushort u = c.unicode();
        if (u < 0x20 || u == 0x7F || (u >= 0x80 && u < 0xA0) || c.category() == QChar::Other_Format)
            c = QLatin1Char(' ');
    }
    return out;
}

QString displayName(const DiscoveredDevice &device)
{
    return device.name.isEmpty() ? device.address.toString() : printable(device.name, 80);
}

// Message boxes guess rich text by default; these never do. Non-blocking, so
// they are safe to raise from inside a socket or D-Bus handler.
void notifyPlain(QWidget *parent, QMessageBox::Icon icon, const QString &title, const QString &text)
{
    auto *box = new QMessageBox(icon, title, text, QMessageBox::Ok, parent);
    box->setTextFormat(Qt::PlainText);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->open();
}

// Blocking: only for answers to a user action, never from a socket handler.
bool askPlain(QWidget *parent, const QString &title, const QString &text)
{
    QMessageBox box(QMessageBox::Question, title, text, QMessageBox::Yes | QMessageBox::No, parent);
    box.setTextFormat(Qt::PlainText);
    box.setDefaultButton(QMessageBox::No);
    return box.exec() == QMessageBox::Yes;
}

// Rank drives the sort order of the list: usable boxes first.
int compatibilityRank(const DiscoveredDevice &device)
{
    switch (device.compatibility) {
    case DiscoveredDevice::Compatible:   return 0;
    case DiscoveredDevice::Probing:      return 1;
    case DiscoveredDevice::Unknown:      return device.previouslyKnown ? 2 : 4;
    case DiscoveredDevice::ProbeFailed:  return 5;
    case DiscoveredDevice::Incompatible: return 6;
    }
    return 7;
}

QString compatibilityText(const DiscoveredDevice &device)
{
    if (device.skipped && device.compatibility == DiscoveredDevice::Unknown)
        return QObject::tr("Not a box - skipped");
    switch (device.compatibility) {
    case DiscoveredDevice::Compatible:   return QObject::tr("BTerm ready");
    case DiscoveredDevice::Probing:      return QObject::tr("Checking...");
    case DiscoveredDevice::Incompatible: return QObject::tr("No BTerm agent");
    case DiscoveredDevice::ProbeFailed:  return QObject::tr("Unreachable");
    case DiscoveredDevice::Unknown:
    default:
        return device.previouslyKnown ? QObject::tr("Known box") : QObject::tr("Not checked");
    }
}

QColor compatibilityColour(const DiscoveredDevice &device)
{
    switch (device.compatibility) {
    case DiscoveredDevice::Compatible:   return QColor(0x3C, 0xA7, 0x55);
    case DiscoveredDevice::Incompatible: return QColor(0x88, 0x88, 0x88);
    case DiscoveredDevice::ProbeFailed:  return QColor(0xC0, 0x7A, 0x2A);
    default:                             return QColor();
    }
}

// Keeps the list ordered by usefulness instead of alphabetically.
class DeviceItem : public QTreeWidgetItem
{
public:
    using QTreeWidgetItem::QTreeWidgetItem;

    bool operator<(const QTreeWidgetItem &other) const override
    {
        const int mine = data(1, Qt::UserRole).toInt();
        const int theirs = other.data(1, Qt::UserRole).toInt();
        if (mine != theirs)
            return mine < theirs;
        return text(0).localeAwareCompare(other.text(0)) < 0;
    }
};

} // namespace

MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent)
{
    setWindowTitle(tr("BTerm"));

    m_scanner = new DeviceScanner(this);
    m_connection = new BTermConnection(this);

    buildUi();
    buildActions();

    connect(m_scanner, &DeviceScanner::deviceChanged, this, &MainWindow::onDeviceChanged);
    connect(m_scanner, &DeviceScanner::log, this, &MainWindow::appendLog);
    connect(m_scanner, &DeviceScanner::phaseChanged, this, [this](const QString &phase, bool busy) {
        m_statusLabel->setText(phase);
        m_scanAction->setEnabled(!busy);
        updateActions();
    });
    connect(m_scanner, &DeviceScanner::finished, this, [this]() { updateActions(); });

    connect(m_connection, &BTermConnection::stateChanged, this, &MainWindow::onConnectionState);
    connect(m_connection, &BTermConnection::log, this, &MainWindow::appendLog);
    connect(m_connection, &BTermConnection::readyToSignIn, this,
            [this](const QJsonObject &) { askForCredentials(); });
    connect(m_connection, &BTermConnection::hostKeyChanged, this, &MainWindow::onHostKeyChanged);
    connect(m_connection, &BTermConnection::pairingConfirmationRequested, this,
            &MainWindow::onPairingConfirmation);
    connect(m_connection, &BTermConnection::dataReceived, this, [this](const QByteArray &bytes) {
        m_terminal->terminal()->feed(bytes);
    });
    connect(m_connection, &BTermConnection::sessionEnded, this, [this](int code, const QString &reason) {
        closeSessionDialogs();
        writeNotice(tr("Session closed (%1)").arg(reason.isEmpty() ? QString::number(code) : reason));
        m_terminal->setSessionActive(false);
        m_scanner->refreshPairingState();
        updateActions();
    });
    connect(m_connection, &BTermConnection::failed, this, [this](const QString &reason) {
        closeSessionDialogs(); // do not leave a dialog over a dead link
        appendLog(tr("Error: %1").arg(reason));
        writeNotice(reason);
        m_terminal->setSessionActive(false);
        m_statusLabel->setText(printable(reason));
        updateActions();
    });
    connect(m_connection, &BTermConnection::authenticationResult, this,
            [this](bool ok, const QString &message, bool needsPairing) {
                if (ok) {
                    m_terminal->setSessionActive(true);
                    m_terminal->setFocus();
                    m_connection->sendResize(m_terminal->columns(), m_terminal->rows());
                    writeNotice(tr("Connected to %1 as %2")
                                    .arg(m_connection->peerName(), m_pendingUser));
                    updateActions();
                    return;
                }
                writeNotice(tr("Sign-in refused: %1").arg(message));
                m_lastAuthError = printable(message, 200);
                if (needsPairing) {
                    notifyPlain(this, QMessageBox::Warning, tr("Pairing required"),
                                tr("%1\n\nPair with the box, then connect again.")
                                    .arg(m_lastAuthError));
                    m_lastAuthError.clear();
                    m_connection->close();
                    return;
                }
                askForCredentials(); // straight back to the dialog with the error shown
            });

    connect(m_terminal, &TerminalWidget::sendData, this, [this](const QByteArray &bytes) {
        m_connection->sendData(bytes);
    });
    connect(m_terminal, &TerminalWidget::geometryChanged, this, [this](int columns, int rows) {
        m_sizeLabel->setText(QStringLiteral("%1x%2").arg(columns).arg(rows));
        m_connection->sendResize(columns, rows);
    });
    connect(m_terminal->terminal(), &term::Terminal::titleChanged, this, [this](const QString &title) {
        setWindowTitle(title.isEmpty() ? tr("BTerm")
                                       : QStringLiteral("BTerm - %1").arg(title));
    });
    connect(m_terminal->terminal(), &term::Terminal::bell, this, []() { QApplication::beep(); });

    QSettings settings;
    restoreGeometry(settings.value(QStringLiteral("window/geometry")).toByteArray());
    restoreState(settings.value(QStringLiteral("window/state")).toByteArray());
    const int fontSize = settings.value(QStringLiteral("terminal/fontSize"), 11).toInt();
    QFont font = m_terminal->terminalFont();
    font.setPointSize(fontSize);
    m_terminal->setTerminalFont(font);

    m_adapterLabel->setText(m_scanner->adapterDescription());
    if (!m_scanner->adapterAvailable()) {
        writeNotice(tr("No Bluetooth adapter found on this computer."));
    } else {
        writeNotice(tr("Scanning for boxes running BTermAgent..."));
        startScan();
    }
    updateActions();
}

void MainWindow::buildUi()
{
    m_terminal = new TerminalWidget(this);
    setCentralWidget(m_terminal);
    setAcceptDrops(true); // drop a file anywhere on the window to send it

    // --- devices ---
    auto *dock = new QDockWidget(tr("Boxes"), this);
    dock->setObjectName(QStringLiteral("devicesDock"));
    dock->setAllowedAreas(Qt::LeftDockWidgetArea | Qt::RightDockWidgetArea);

    m_deviceList = new QTreeWidget(dock);
    m_deviceList->setColumnCount(4);
    m_deviceList->setHeaderLabels({tr("Name"), tr("Status"), tr("Paired"), tr("Signal")});
    m_deviceList->setRootIsDecorated(false);
    m_deviceList->setAlternatingRowColors(true);
    m_deviceList->setSelectionMode(QAbstractItemView::SingleSelection);
    m_deviceList->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_deviceList->setMinimumWidth(320);
    connect(m_deviceList, &QTreeWidget::itemDoubleClicked, this,
            [this](QTreeWidgetItem *, int) { connectToSelected(); });
    connect(m_deviceList, &QTreeWidget::itemSelectionChanged, this, [this]() { updateActions(); });

    dock->setWidget(m_deviceList);
    addDockWidget(Qt::LeftDockWidgetArea, dock);

    // --- log ---
    auto *logDock = new QDockWidget(tr("Bluetooth log"), this);
    logDock->setObjectName(QStringLiteral("logDock"));
    m_log = new QPlainTextEdit(logDock);
    m_log->setReadOnly(true);
    m_log->setMaximumBlockCount(2000);
    logDock->setWidget(m_log);
    addDockWidget(Qt::BottomDockWidgetArea, logDock);
    logDock->hide();

    // --- status bar ---
    m_statusLabel = new QLabel(tr("Idle"), this);
    m_sizeLabel = new QLabel(QStringLiteral("80x24"), this);
    m_adapterLabel = new QLabel(this);
    // Status text quotes device names and box messages: never markup.
    m_statusLabel->setTextFormat(Qt::PlainText);
    m_adapterLabel->setTextFormat(Qt::PlainText);
    statusBar()->addWidget(m_statusLabel, 1);
    statusBar()->addPermanentWidget(m_sizeLabel);
    statusBar()->addPermanentWidget(m_adapterLabel);

    // Menus need the dock widgets to exist, so the View menu is filled here.
    m_viewMenu = menuBar()->addMenu(tr("&View"));
    m_viewMenu->addAction(dock->toggleViewAction());
    m_viewMenu->addAction(logDock->toggleViewAction());
    m_viewMenu->addSeparator();
}

void MainWindow::buildActions()
{
    m_scanAction = new QAction(tr("&Scan"), this);
    m_scanAction->setShortcut(QKeySequence::Refresh);
    connect(m_scanAction, &QAction::triggered, this, &MainWindow::startScan);

    // During a session the terminal claims every key it can encode (Ctrl+D is
    // EOF, Ctrl+Q is XON...), so window shortcuts live on Ctrl+Shift, like in
    // other terminal emulators.
    m_connectAction = new QAction(tr("&Connect"), this);
    m_connectAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+N")));
    connect(m_connectAction, &QAction::triggered, this, &MainWindow::connectToSelected);

    m_disconnectAction = new QAction(tr("&Disconnect"), this);
    m_disconnectAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+D")));
    connect(m_disconnectAction, &QAction::triggered, this, &MainWindow::disconnectSession);

    m_addressAction = new QAction(tr("Connect to &address..."), this);
    connect(m_addressAction, &QAction::triggered, this, &MainWindow::connectByAddress);

    m_sendFileAction = new QAction(tr("Send &file..."), this);
    m_sendFileAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+S")));
    m_sendFileAction->setStatusTip(tr("Copy a file from this computer to the box"));
    connect(m_sendFileAction, &QAction::triggered, this, [this]() { sendFile(); });

    m_forgetAction = new QAction(tr("&Forget box identity..."), this);
    m_forgetAction->setStatusTip(tr("Forget the host key remembered for the selected box"));
    connect(m_forgetAction, &QAction::triggered, this, &MainWindow::forgetSelectedIdentity);

    m_probeAllAction = new QAction(tr("Check &every device type"), this);
    m_probeAllAction->setCheckable(true);
    m_probeAllAction->setToolTip(tr("By default only computer-class devices are queried, so a "
                                    "scan does not stall on headsets and phones."));
    connect(m_probeAllAction, &QAction::toggled, this, [this](bool enabled) {
        m_scanner->setProbeAllDeviceTypes(enabled);
    });

    auto *quitAction = new QAction(tr("&Quit"), this);
    quitAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+Q")));
    connect(quitAction, &QAction::triggered, this, &QWidget::close);

    auto *copyAction = new QAction(tr("&Copy"), this);
    copyAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+C")));
    connect(copyAction, &QAction::triggered, m_terminal, &TerminalWidget::copySelectionToClipboard);

    auto *pasteAction = new QAction(tr("&Paste"), this);
    pasteAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+V")));
    connect(pasteAction, &QAction::triggered, m_terminal, &TerminalWidget::pasteFromClipboard);

    auto *clearAction = new QAction(tr("Clear &scrollback"), this);
    connect(clearAction, &QAction::triggered, m_terminal, &TerminalWidget::clearScreen);

    auto *resetAction = new QAction(tr("&Reset terminal"), this);
    connect(resetAction, &QAction::triggered, m_terminal, &TerminalWidget::resetTerminal);

    auto *zoomIn = new QAction(tr("Zoom &in"), this);
    zoomIn->setShortcuts({QKeySequence(QStringLiteral("Ctrl+Shift++")),
                          QKeySequence(QStringLiteral("Ctrl+Shift+="))});
    connect(zoomIn, &QAction::triggered, this, [this]() { m_terminal->changeFontSize(1); });

    auto *zoomOut = new QAction(tr("Zoom &out"), this);
    zoomOut->setShortcuts({QKeySequence(QStringLiteral("Ctrl+Shift+_")),
                           QKeySequence(QStringLiteral("Ctrl+Shift+-"))});
    connect(zoomOut, &QAction::triggered, this, [this]() { m_terminal->changeFontSize(-1); });

    auto *about = new QAction(tr("&About BTerm"), this);
    connect(about, &QAction::triggered, this, [this]() {
        QMessageBox::about(this, tr("About BTerm"),
                           tr("<b>BTerm %1</b><br><br>"
                              "A terminal over Bluetooth, for boxes with no network set up yet.<br>"
                              "Install <tt>BTermAgent</tt> on the box, pair, sign in.<br><br>"
                              "Adapter: %2")
                               .arg(QStringLiteral(BTERM_VERSION),
                                    m_scanner->adapterDescription().toHtmlEscaped()));
    });

    QMenuBar *bar = menuBar();
    QMenu    *sessionMenu = new QMenu(tr("&Session"), this);
    bar->insertMenu(bar->actions().value(0), sessionMenu);
    sessionMenu->addAction(m_scanAction);
    sessionMenu->addAction(m_connectAction);
    sessionMenu->addAction(m_addressAction);
    sessionMenu->addAction(m_disconnectAction);
    sessionMenu->addSeparator();
    sessionMenu->addAction(m_sendFileAction);
    sessionMenu->addSeparator();
    sessionMenu->addAction(m_forgetAction);
    sessionMenu->addAction(m_probeAllAction);
    sessionMenu->addSeparator();
    sessionMenu->addAction(quitAction);

    QMenu *editMenu = new QMenu(tr("&Edit"), this);
    bar->insertMenu(bar->actions().value(1), editMenu);
    editMenu->addAction(copyAction);
    editMenu->addAction(pasteAction);
    editMenu->addSeparator();
    editMenu->addAction(clearAction);
    editMenu->addAction(resetAction);

    m_viewMenu->addAction(zoomIn);
    m_viewMenu->addAction(zoomOut);

    QMenu *helpMenu = bar->addMenu(tr("&Help"));
    helpMenu->addAction(about);

    auto *toolBar = addToolBar(tr("Main"));
    toolBar->setObjectName(QStringLiteral("mainToolBar"));
    toolBar->setMovable(false);
    toolBar->addAction(m_scanAction);
    toolBar->addAction(m_connectAction);
    toolBar->addAction(m_disconnectAction);
    toolBar->addAction(m_sendFileAction);
    toolBar->addSeparator();
    toolBar->addAction(zoomOut);
    toolBar->addAction(zoomIn);
}

void MainWindow::startScan()
{
    m_deviceList->clear();
    for (const DiscoveredDevice &device : m_scanner->devices())
        onDeviceChanged(device);
    m_scanner->start();
}

QTreeWidgetItem *MainWindow::itemFor(const QBluetoothAddress &address) const
{
    for (int i = 0; i < m_deviceList->topLevelItemCount(); ++i) {
        QTreeWidgetItem *item = m_deviceList->topLevelItem(i);
        if (item->data(0, Qt::UserRole).toString() == address.toString())
            return item;
    }
    return nullptr;
}

void MainWindow::onDeviceChanged(const DiscoveredDevice &device)
{
    QTreeWidgetItem *item = itemFor(device.address);
    if (!item) {
        item = new DeviceItem(m_deviceList);
        item->setData(0, Qt::UserRole, device.address.toString());
    }
    item->setData(1, Qt::UserRole, compatibilityRank(device));

    item->setText(0, device.name.isEmpty() ? device.address.toString() : device.name);
    item->setToolTip(0, device.address.toString());
    item->setText(1, compatibilityText(device));
    item->setText(2, device.paired ? tr("yes") : tr("no"));
    item->setText(3, device.rssi != 0 ? QStringLiteral("%1 dBm").arg(device.rssi) : QString());

    const QColor colour = compatibilityColour(device);
    if (colour.isValid())
        item->setForeground(1, colour);

    QFont font = item->font(0);
    font.setBold(device.compatibility == DiscoveredDevice::Compatible);
    item->setFont(0, font);

    // Compatible boxes float to the top of the list.
    m_deviceList->sortItems(1, Qt::AscendingOrder);
}

DiscoveredDevice MainWindow::selectedDevice(bool *ok) const
{
    if (ok)
        *ok = false;
    QTreeWidgetItem *item = m_deviceList->currentItem();
    if (!item)
        return {};
    const QBluetoothAddress address(item->data(0, Qt::UserRole).toString());
    const int               index = m_scanner->indexOf(address);
    if (index < 0)
        return {};
    if (ok)
        *ok = true;
    return m_scanner->devices()[index];
}

void MainWindow::connectToSelected()
{
    bool                   ok = false;
    const DiscoveredDevice device = selectedDevice(&ok);
    if (!ok) {
        notifyPlain(this, QMessageBox::Information, tr("No box selected"),
                    tr("Pick a box in the list, or use Session > Connect to address."));
        return;
    }

    if (device.compatibility != DiscoveredDevice::Compatible
        && !askPlain(this, tr("No agent detected"),
                     tr("No BTerm agent was detected on %1.\n\nTry to connect anyway?")
                         .arg(displayName(device)))) {
        return;
    }

    m_terminal->resetTerminal();
    writeNotice(tr("Connecting to %1...").arg(displayName(device)));
    m_connection->start(device.address, device.name, device.service);
    updateActions();
}

void MainWindow::connectByAddress()
{
    bool          ok = false;
    const QString text = QInputDialog::getText(this, tr("Connect to address"),
                                               tr("Bluetooth address of the box:"), QLineEdit::Normal,
                                               QStringLiteral("00:00:00:00:00:00"), &ok);
    if (!ok || text.trimmed().isEmpty())
        return;

    const QBluetoothAddress address(text.trimmed().toUpper());
    if (address.isNull()) {
        notifyPlain(this, QMessageBox::Warning, tr("Invalid address"),
                    tr("%1 is not a Bluetooth address.").arg(printable(text, 40)));
        return;
    }
    m_scanner->probeAddress(address);
    m_terminal->resetTerminal();
    m_connection->start(address, QString(), QBluetoothServiceInfo());
    updateActions();
}

void MainWindow::disconnectSession()
{
    m_connection->close();
    m_terminal->setSessionActive(false);
    updateActions();
}

void MainWindow::askForCredentials()
{
    if (m_loginDialog || m_connection->state() != BTermConnection::State::SignIn)
        return;

    QSettings     settings;
    const QString address = m_connection->peerAddress().toString();
    const QString lastUser = settings.value(QStringLiteral("users/%1").arg(address)).toString();

    auto *dialog = new LoginDialog(printable(m_connection->peerName(), 80), address,
                                   m_connection->info(), lastUser, this);
    if (!m_lastAuthError.isEmpty()) {
        dialog->showError(m_lastAuthError);
        m_lastAuthError.clear();
    }
    m_loginDialog = dialog;
    connect(dialog, &QDialog::finished, this,
            [this, dialog](int result) { onLoginFinished(dialog, result); });
    dialog->open();
}

void MainWindow::onLoginFinished(LoginDialog *dialog, int result)
{
    dialog->deleteLater();
    if (dialog != m_loginDialog)
        return; // closed by closeSessionDialogs(): the link went away
    m_loginDialog.clear();

    if (m_connection->state() != BTermConnection::State::SignIn)
        return;
    if (result != QDialog::Accepted) {
        m_connection->close();
        return;
    }
    const QString user = dialog->user();
    if (user.isEmpty()) {
        m_lastAuthError = tr("Enter a user name.");
        askForCredentials();
        return;
    }

    if (m_connection->info().value(QStringLiteral("first_contact")).toBool()) {
        // Sign in stays disabled until the box is ticked; this is the backstop.
        if (!dialog->trustsNewKey()) {
            m_connection->close();
            return;
        }
        m_connection->trustPeerKey();
    }

    QSettings     settings;
    const QString key = QStringLiteral("users/%1").arg(m_connection->peerAddress().toString());
    if (dialog->rememberUser())
        settings.setValue(key, user);
    else
        settings.remove(key);

    m_pendingUser = user;
    if (!m_connection->authenticate(user, dialog->password(), m_terminal->columns(),
                                    m_terminal->rows())) {
        writeNotice(tr("The identity of the box is not trusted; nothing was sent."));
        m_connection->close();
    }
}

void MainWindow::onHostKeyChanged(const QString &remembered, const QString &presented)
{
    const QBluetoothAddress address = m_connection->peerAddress();
    const QString           name = printable(m_connection->peerName(), 80);

    auto *box = new QMessageBox(
        QMessageBox::Critical, tr("Box identity changed"),
        tr("%1 (%2) presented a different identity than the one remembered for it.\n\n"
           "Remembered: %3\n"
           "Presented:  %4\n\n"
           "Nothing was sent to it and the connection was closed.\n\n"
           "This is expected after BTermAgent was reinstalled or its host key deleted. "
           "Otherwise another device may be impersonating the box. Run "
           "\"sudo BTermAgent --fingerprint\" on the box: only if it prints the new "
           "fingerprint, forget the old identity and connect again.")
            .arg(name, address.toString(), remembered, presented),
        QMessageBox::NoButton, this);
    box->setTextFormat(Qt::PlainText);
    box->setTextInteractionFlags(Qt::TextSelectableByMouse);
    QPushButton *forget = box->addButton(tr("Forget old identity"), QMessageBox::DestructiveRole);
    box->addButton(QMessageBox::Close);
    box->setDefaultButton(QMessageBox::Close);
    box->setAttribute(Qt::WA_DeleteOnClose);
    connect(box, &QMessageBox::buttonClicked, this,
            [this, address, name, forget, remembered](QAbstractButton *button) {
                if (button != forget)
                    return;
                // Only the identity this dialog was about: never a newer one
                // the user accepted meanwhile.
                if (BTermConnection::pinnedFingerprint(address) == remembered)
                    BTermConnection::forgetHostKey(address);
                writeNotice(tr("Forgot the identity of %1. The next connection will show its "
                               "fingerprint for you to check.")
                                .arg(name));
            });
    box->open();
}

void MainWindow::onPairingConfirmation(const QString &code)
{
    if (QMessageBox *previous = m_pairingBox) {
        m_pairingBox.clear();
        previous->reject();
    }
    auto *box = new QMessageBox(
        QMessageBox::Question, tr("Confirm pairing"),
        tr("Bluetooth asks to confirm pairing with %1.\n\nCode: %2\n\nIf the box shows a code, "
           "check that it is the same. Confirm only if you are pairing with your box right now.")
            .arg(printable(m_connection->peerName(), 80), printable(code, 16)),
        QMessageBox::Yes | QMessageBox::No, this);
    box->setTextFormat(Qt::PlainText);
    box->setDefaultButton(QMessageBox::No);
    box->setAttribute(Qt::WA_DeleteOnClose);
    m_pairingBox = box;
    connect(box, &QDialog::finished, this, [this, box](int result) {
        if (box != m_pairingBox)
            return; // dismissed because the connection went away
        m_pairingBox.clear();
        m_connection->confirmPairing(result == QMessageBox::Yes);
    });
    box->open();
}

void MainWindow::forgetSelectedIdentity()
{
    bool                   ok = false;
    const DiscoveredDevice device = selectedDevice(&ok);
    if (!ok)
        return;
    const QString name = displayName(device);
    const QString pinned = BTermConnection::pinnedFingerprint(device.address);
    if (pinned.isEmpty()) {
        notifyPlain(this, QMessageBox::Information, tr("Forget box identity"),
                    tr("No identity is remembered for %1.").arg(name));
        return;
    }
    if (!askPlain(this, tr("Forget box identity"),
                  tr("Forget the identity remembered for %1?\n\n%2\n\nThe next connection will "
                     "show the box's fingerprint again for you to check.")
                      .arg(name, pinned))) {
        return;
    }
    BTermConnection::forgetHostKey(device.address);
    appendLog(tr("Forgot the identity of %1 (%2)").arg(device.address.toString(), pinned));
}

void MainWindow::closeSessionDialogs()
{
    if (LoginDialog *dialog = m_loginDialog) {
        m_loginDialog.clear(); // its finished() is then ignored
        dialog->reject();
    }
    if (QMessageBox *box = m_pairingBox) {
        m_pairingBox.clear();
        box->reject();
    }
}

void MainWindow::onConnectionState(BTermConnection::State state, const QString &detail)
{
    m_statusLabel->setText(printable(detail));
    if (state == BTermConnection::State::Idle) {
        m_terminal->setSessionActive(false);
        closeSessionDialogs();
    }
    updateActions();
}

void MainWindow::sendFile(const QString &localPath)
{
    if (m_connection->state() != BTermConnection::State::Ready) {
        writeNotice(tr("Sign in to a box before sending a file."));
        return;
    }
    if (!m_connection->supportsFileUpload()) {
        writeNotice(tr("This box runs an agent that cannot receive files. Update it."));
        return;
    }

    if (!m_sendFileDialog) {
        m_sendFileDialog = new SendFileDialog(m_connection, this);
        connect(m_sendFileDialog, &SendFileDialog::notice, this, [this](const QString &text) {
            appendLog(text);
            writeNotice(text);
        });
    }
    if (!localPath.isEmpty())
        m_sendFileDialog->setLocalFile(localPath);
    m_sendFileDialog->show();
    m_sendFileDialog->raise();
    m_sendFileDialog->activateWindow();
}

void MainWindow::dragEnterEvent(QDragEnterEvent *event)
{
    if (event->mimeData()->hasUrls()
        && m_connection->state() == BTermConnection::State::Ready
        && m_connection->supportsFileUpload()) {
        event->acceptProposedAction();
    }
}

void MainWindow::dropEvent(QDropEvent *event)
{
    for (const QUrl &url : event->mimeData()->urls()) {
        if (!url.isLocalFile())
            continue;
        const QString path = url.toLocalFile();
        if (QFileInfo(path).isFile()) {
            sendFile(path);
            event->acceptProposedAction();
            return;
        }
    }
}

void MainWindow::updateActions()
{
    const bool connected = m_connection->active();
    const bool signedIn = m_connection->state() == BTermConnection::State::Ready;
    const bool selected = !m_deviceList->selectedItems().isEmpty();
    m_connectAction->setEnabled(!connected && selected);
    m_forgetAction->setEnabled(!connected && selected);
    m_addressAction->setEnabled(!connected);
    m_disconnectAction->setEnabled(connected);
    m_scanAction->setEnabled(!m_scanner->busy());
    m_sendFileAction->setEnabled(signedIn && m_connection->supportsFileUpload());
}

void MainWindow::appendLog(const QString &text)
{
    m_log->appendPlainText(QStringLiteral("%1  %2")
                               .arg(QTime::currentTime().toString(QStringLiteral("HH:mm:ss")), text));
}

void MainWindow::writeNotice(const QString &text)
{
    // Notices are written into the terminal itself, the way a serial terminal
    // reports its own state.
    const QString clean = printable(text);
    m_terminal->terminal()->feed(
        QByteArray("\r\n\033[38;5;245m-- ") + clean.toUtf8() + QByteArray(" --\033[0m\r\n"));
    appendLog(clean);
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (m_connection->active()) {
        const auto answer = QMessageBox::question(this, tr("Close BTerm"),
                                                  tr("A session is still open. Close it?"),
                                                  QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            event->ignore();
            return;
        }
    }

    QSettings settings;
    settings.setValue(QStringLiteral("window/geometry"), saveGeometry());
    settings.setValue(QStringLiteral("window/state"), saveState());
    settings.setValue(QStringLiteral("terminal/fontSize"), m_terminal->terminalFont().pointSize());

    m_connection->close();
    m_scanner->stop();
    event->accept();
}
