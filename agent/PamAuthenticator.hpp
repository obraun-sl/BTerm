#pragma once

// Password checking through PAM, so the box's real policy applies (pam_unix,
// sssd, account expiry, nologin...) instead of a hand-rolled shadow lookup.
//
// pam_authenticate() blocks - pam_unix sleeps ~2 s on a wrong password - so it
// runs on a worker thread. The resulting handle stays open for the lifetime of
// the session and is closed from the main thread.

#include <QByteArray>
#include <QFuture>
#include <QObject>
#include <QString>
#include <QStringList>

struct pam_handle;
typedef struct pam_handle pam_handle_t;

class PamAuthenticator : public QObject
{
    Q_OBJECT

public:
    explicit PamAuthenticator(QString service, QObject *parent = nullptr);
    ~PamAuthenticator() override;

    // Emits finished() when done. The password buffer is wiped in place as
    // soon as PAM is through with it - the caller must not wipe or reuse it
    // in the meantime, the worker thread still reads it.
    void authenticate(const QString &user, const QByteArray &password,
                      const QString &remoteHost, const QString &tty);

    bool        sessionOpen() const { return m_sessionOpen; }
    QStringList sessionEnvironment() const { return m_environment; }
    void        closeSession();

signals:
    void finished(bool ok, const QString &message);

private:
    struct Outcome {
        bool          ok = false;
        QString       message;
        pam_handle_t *handle = nullptr;
        bool          sessionOpen = false;
        QStringList   environment;
    };

    static Outcome run(const QString &service, const QString &user, QByteArray password,
                       const QString &remoteHost, const QString &tty);
    static void    release(const Outcome &outcome);

    QString       m_service;
    pam_handle_t *m_handle = nullptr;
    bool          m_sessionOpen = false;
    QStringList   m_environment;
    bool          m_busy = false;
    QFuture<Outcome> m_future;
};
