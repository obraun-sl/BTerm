#include "agent/PamAuthenticator.hpp"

#include "common/SecureChannel.hpp"

#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>

#include <security/pam_appl.h>
#include <cstdlib>
#include <cstring>

namespace {

struct ConvData {
    QByteArray password;
};

// Non-interactive conversation: every secret prompt gets the one password we
// were handed, informational messages are dropped.
int btermConv(int numMsg, const struct pam_message **msg,
              struct pam_response **resp, void *appdata)
{
    if (numMsg <= 0 || numMsg > PAM_MAX_NUM_MSG)
        return PAM_CONV_ERR;

    auto *data = static_cast<ConvData *>(appdata);
    auto *replies = static_cast<struct pam_response *>(calloc(size_t(numMsg), sizeof(struct pam_response)));
    if (!replies)
        return PAM_BUF_ERR;

    for (int i = 0; i < numMsg; ++i) {
        switch (msg[i]->msg_style) {
        case PAM_PROMPT_ECHO_OFF:
            replies[i].resp = strdup(data ? data->password.constData() : "");
            if (!replies[i].resp) {
                for (int j = 0; j < i; ++j)
                    free(replies[j].resp);
                free(replies);
                return PAM_BUF_ERR;
            }
            break;
        case PAM_PROMPT_ECHO_ON:
            // A module asking for something other than the password (a second
            // factor, for instance) cannot be satisfied from here.
            for (int j = 0; j < i; ++j)
                free(replies[j].resp);
            free(replies);
            return PAM_CONV_ERR;
        case PAM_ERROR_MSG:
        case PAM_TEXT_INFO:
        default:
            replies[i].resp = nullptr;
            break;
        }
        replies[i].resp_retcode = 0;
    }

    *resp = replies;
    return PAM_SUCCESS;
}

QString describe(pam_handle_t *handle, int rc, const QString &fallback)
{
    const char *text = pam_strerror(handle, rc);
    if (!text || !*text)
        return fallback;
    return QString::fromLocal8Bit(text);
}

} // namespace

PamAuthenticator::PamAuthenticator(QString service, QObject *parent)
    : QObject(parent), m_service(std::move(service))
{
}

PamAuthenticator::~PamAuthenticator()
{
    if (m_busy) {
        // A client that hangs up during the ~2 s pam_unix delay would
        // otherwise leave the handle - and the session it opened - behind.
        m_future.waitForFinished();
        release(m_future.result());
        m_busy = false;
        return;
    }
    closeSession();
}

void PamAuthenticator::release(const Outcome &outcome)
{
    if (!outcome.handle)
        return;
    if (outcome.sessionOpen)
        pam_close_session(outcome.handle, 0);
    pam_setcred(outcome.handle, PAM_DELETE_CRED);
    pam_end(outcome.handle, PAM_SUCCESS);
}

PamAuthenticator::Outcome PamAuthenticator::run(const QString &service, const QString &user,
                                                QByteArray password, const QString &remoteHost,
                                                const QString &tty)
{
    Outcome outcome;
    ConvData data{password};

    struct pam_conv conv;
    conv.conv = btermConv;
    conv.appdata_ptr = &data;

    pam_handle_t *handle = nullptr;
    int rc = pam_start(service.toLocal8Bit().constData(), user.toLocal8Bit().constData(), &conv, &handle);
    if (rc != PAM_SUCCESS) {
        outcome.message = QStringLiteral("PAM unavailable (%1)").arg(describe(nullptr, rc, QString::number(rc)));
        bterm::secureWipe(data.password); // the one shared buffer, wherever it is referenced
        return outcome;
    }

    if (!remoteHost.isEmpty())
        pam_set_item(handle, PAM_RHOST, remoteHost.toLocal8Bit().constData());
    if (!tty.isEmpty())
        pam_set_item(handle, PAM_TTY, tty.toLocal8Bit().constData());

    rc = pam_authenticate(handle, 0);
    // The password is of no further use once the auth stack has run. Every
    // QByteArray handed down here shares one buffer, so this reaches the
    // caller's copy too.
    bterm::secureWipe(data.password);
    password.clear();

    if (rc != PAM_SUCCESS) {
        outcome.message = (rc == PAM_AUTH_ERR || rc == PAM_USER_UNKNOWN)
                              ? QStringLiteral("Authentication failed")
                              : describe(handle, rc, QStringLiteral("Authentication failed"));
        pam_end(handle, rc);
        return outcome;
    }

    rc = pam_acct_mgmt(handle, 0);
    if (rc == PAM_NEW_AUTHTOK_REQD) {
        outcome.message = QStringLiteral("Password expired - change it from a console first");
        pam_end(handle, rc);
        return outcome;
    }
    if (rc != PAM_SUCCESS) {
        outcome.message = describe(handle, rc, QStringLiteral("Account not available"));
        pam_end(handle, rc);
        return outcome;
    }

    // A module may rewrite PAM_USER (case folding, aliases). The policy
    // checks and the shell both use the requested name, so refuse rather
    // than let them disagree about which account this is.
    const void *item = nullptr;
    if (pam_get_item(handle, PAM_USER, &item) != PAM_SUCCESS || !item
        || std::strcmp(static_cast<const char *>(item), user.toLocal8Bit().constData()) != 0) {
        outcome.message = QStringLiteral("Account not available");
        pam_end(handle, PAM_PERM_DENIED);
        return outcome;
    }

    rc = pam_setcred(handle, PAM_ESTABLISH_CRED);
    if (rc != PAM_SUCCESS) {
        outcome.message = describe(handle, rc, QStringLiteral("Cannot establish credentials"));
        pam_end(handle, rc);
        return outcome;
    }

    rc = pam_open_session(handle, 0);
    if (rc != PAM_SUCCESS) {
        outcome.message = describe(handle, rc, QStringLiteral("Cannot open a session"));
        pam_setcred(handle, PAM_DELETE_CRED);
        pam_end(handle, rc);
        return outcome;
    }

    if (char **env = pam_getenvlist(handle)) {
        for (char **it = env; *it; ++it) {
            outcome.environment << QString::fromLocal8Bit(*it);
            free(*it);
        }
        free(env);
    }

    outcome.ok = true;
    outcome.handle = handle;
    outcome.sessionOpen = true;
    return outcome;
}

void PamAuthenticator::authenticate(const QString &user, const QByteArray &password,
                                    const QString &remoteHost, const QString &tty)
{
    if (m_busy) {
        emit finished(false, QStringLiteral("An authentication is already in progress"));
        return;
    }
    m_busy = true;

    auto *watcher = new QFutureWatcher<Outcome>(this);
    connect(watcher, &QFutureWatcher<Outcome>::finished, this, [this, watcher]() {
        const Outcome outcome = watcher->result();
        watcher->deleteLater();
        m_busy = false;
        m_handle = outcome.handle;
        m_sessionOpen = outcome.sessionOpen;
        m_environment = outcome.environment;
        emit finished(outcome.ok, outcome.message);
    });
    // Wrapped in a lambda: Qt 5's QtConcurrent::run() argument-count overloads
    // are limited, a nullary callable always works.
    const QString service = m_service;
    m_future = QtConcurrent::run([service, user, password, remoteHost, tty]() {
        return PamAuthenticator::run(service, user, password, remoteHost, tty);
    });
    watcher->setFuture(m_future);
}

void PamAuthenticator::closeSession()
{
    if (!m_handle)
        return;
    if (m_sessionOpen) {
        pam_close_session(m_handle, 0);
        m_sessionOpen = false;
    }
    pam_setcred(m_handle, PAM_DELETE_CRED);
    pam_end(m_handle, PAM_SUCCESS);
    m_handle = nullptr;
    m_environment.clear();
}
