#pragma once

// One passwd lookup, done before fork(): name service lookups (NSS, sssd,
// LDAP) take locks and allocate, which a child of a threaded process may not
// do. The child only ever calls setgroups/setgid/setuid with what is here.

#include <QByteArray>
#include <QString>
#include <QVector>

#include <sys/types.h>

struct UserAccount {
    QByteArray     name;   // exactly as passwd spells it
    uid_t          uid = 0;
    gid_t          gid = 0;
    QByteArray     home;   // "/" when unset
    QByteArray     shell;  // as passwd has it, possibly empty
    QVector<gid_t> groups; // supplementary groups, primary included

    // Rejects names no account can have - control characters, NUL, '/' - so
    // that PAM, getpwnam and the log all agree on which account is meant.
    static bool isPlausibleName(const QString &name);

    // False when there is no such account; error says why for the log.
    static bool lookup(const QString &name, UserAccount *account, QString *error);

    bool hasLoginShell() const;
};
