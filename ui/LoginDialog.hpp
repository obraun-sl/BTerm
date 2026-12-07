#pragma once

#include <QDialog>
#include <QJsonObject>

class QComboBox;
class QLineEdit;
class QCheckBox;
class QLabel;
class QPushButton;

// Asks for the credentials of an account on the box. The account list comes
// from the agent, inside the encrypted channel, when it is willing to share
// it. On the first connection to a box it also shows the box's host key
// fingerprint and will not sign in until the user says they trust it.
//
// Everything shown here comes from the box, so it is displayed as plain text
// only: a box name or model string must never be able to render markup.
class LoginDialog : public QDialog
{
    Q_OBJECT

public:
    LoginDialog(const QString &deviceName, const QString &address, const QJsonObject &info,
                const QString &lastUser, QWidget *parent = nullptr);

    QString user() const;
    QString password() const;
    bool    rememberUser() const;
    // True when this was a first contact and the user accepted the key.
    bool    trustsNewKey() const;

    void showError(const QString &message);

private:
    void updateSignInButton();

    QComboBox   *m_user = nullptr;
    QLineEdit   *m_password = nullptr;
    QCheckBox   *m_remember = nullptr;
    QCheckBox   *m_trust = nullptr;
    QLabel      *m_error = nullptr;
    QPushButton *m_signIn = nullptr;
};
