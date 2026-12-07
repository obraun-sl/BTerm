#include "LoginDialog.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFont>
#include <QFormLayout>
#include <QFrame>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>

namespace {

QLabel *plainLabel(const QString &text, QWidget *parent)
{
    auto *label = new QLabel(parent);
    label->setTextFormat(Qt::PlainText);
    label->setText(text);
    label->setWordWrap(true);
    return label;
}

// A fingerprint is one unbreakable token that the user compares character by
// character: never wrapped, never clipped - the dialog grows to fit it.
QLabel *fingerprintLabel(const QString &text, QWidget *parent)
{
    auto *label = new QLabel(parent);
    label->setTextFormat(Qt::PlainText);
    label->setText(text);
    label->setWordWrap(false);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    QFont mono = label->font();
    mono.setFamily(QStringLiteral("monospace"));
    mono.setStyleHint(QFont::Monospace);
    label->setFont(mono);
    return label;
}

// Strings from the box are bounded and single-line before they reach a widget.
QString fromBox(const QJsonObject &info, const char *key)
{
    QString text = info.value(QLatin1String(key)).toString().left(120);
    for (QChar &c : text) {
        if (c.category() == QChar::Other_Control || c.category() == QChar::Other_Format)
            c = QLatin1Char(' ');
    }
    return text.trimmed();
}

} // namespace

LoginDialog::LoginDialog(const QString &deviceName, const QString &address,
                         const QJsonObject &info, const QString &lastUser, QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(tr("Sign in to %1").arg(deviceName));
    setModal(true);

    auto *layout = new QVBoxLayout(this);

    const QString host = fromBox(info, "host");
    const QString model = fromBox(info, "model");
    const QString os = fromBox(info, "os");

    auto *title = plainLabel(host.isEmpty() ? deviceName : host, this);
    QFont titleFont = title->font();
    titleFont.setBold(true);
    title->setFont(titleFont);
    layout->addWidget(title);

    QStringList details;
    if (!model.isEmpty())
        details << model;
    if (!os.isEmpty())
        details << os;
    details << address;
    auto *subtitle = plainLabel(details.join(QLatin1Char('\n')), this);
    subtitle->setForegroundRole(QPalette::Mid);
    layout->addWidget(subtitle);

    const QString fingerprint = info.value(QStringLiteral("fingerprint")).toString();
    const bool    firstContact = info.value(QStringLiteral("first_contact")).toBool();
    if (firstContact) {
        auto *frame = new QFrame(this);
        frame->setFrameShape(QFrame::StyledPanel);
        auto *box = new QVBoxLayout(frame);
        box->addWidget(plainLabel(
            tr("First connection to this box. Its identity (host key) is:"), frame));
        box->addWidget(fingerprintLabel(fingerprint, frame));
        box->addWidget(plainLabel(
            tr("Compare it with what \"sudo BTermAgent --fingerprint\" prints on the box (the "
               "installer shows it too). If they differ, you are not talking to your box: cancel."),
            frame));
        m_trust = new QCheckBox(tr("The fingerprints match, trust this box"), frame);
        box->addWidget(m_trust);
        layout->addWidget(frame);
    } else if (!fingerprint.isEmpty()) {
        auto *known = plainLabel(tr("Identity verified (remembered host key):"), this);
        known->setForegroundRole(QPalette::Mid);
        layout->addWidget(known);
        auto *print = fingerprintLabel(fingerprint, this);
        print->setForegroundRole(QPalette::Mid);
        layout->addWidget(print);
    }

    auto *form = new QFormLayout;
    form->setContentsMargins(0, 12, 0, 0);

    m_user = new QComboBox(this);
    m_user->setEditable(true);
    const QJsonArray users = info.value(QStringLiteral("users")).toArray();
    for (const QJsonValue &value : users) {
        const QString name = value.toString().left(64);
        if (!name.isEmpty())
            m_user->addItem(name);
        if (m_user->count() >= 200)
            break;
    }
    if (!lastUser.isEmpty()) {
        const int index = m_user->findText(lastUser);
        if (index >= 0)
            m_user->setCurrentIndex(index);
        else
            m_user->setEditText(lastUser);
    }
    form->addRow(tr("User"), m_user);

    m_password = new QLineEdit(this);
    m_password->setEchoMode(QLineEdit::Password);
    form->addRow(tr("Password"), m_password);

    m_remember = new QCheckBox(tr("Remember this user name"), this);
    m_remember->setChecked(!lastUser.isEmpty());
    form->addRow(QString(), m_remember);

    layout->addLayout(form);

    m_error = plainLabel(QString(), this);
    m_error->setStyleSheet(QStringLiteral("color:#d9534f"));
    m_error->hide();
    layout->addWidget(m_error);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    m_signIn = buttons->button(QDialogButtonBox::Ok);
    m_signIn->setText(tr("Sign in"));
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);

    if (m_trust)
        connect(m_trust, &QCheckBox::toggled, this, [this]() { updateSignInButton(); });
    updateSignInButton();

    if (m_user->currentText().isEmpty())
        m_user->setFocus();
    else
        m_password->setFocus();

    // Sized from the contents, wrapped text included, so nothing overlaps or
    // gets cut whatever the font; it also re-fits when the error line appears.
    layout->setSizeConstraint(QLayout::SetFixedSize);
}

QString LoginDialog::user() const { return m_user->currentText().trimmed(); }
QString LoginDialog::password() const { return m_password->text(); }
bool    LoginDialog::rememberUser() const { return m_remember->isChecked(); }
bool    LoginDialog::trustsNewKey() const { return m_trust && m_trust->isChecked(); }

void LoginDialog::updateSignInButton()
{
    m_signIn->setEnabled(!m_trust || m_trust->isChecked());
}

void LoginDialog::showError(const QString &message)
{
    m_error->setText(message);
    m_error->setVisible(!message.isEmpty());
    m_password->clear();
    m_password->setFocus();
}
