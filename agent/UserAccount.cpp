#include "agent/UserAccount.hpp"

#include <cerrno>
#include <grp.h>
#include <pwd.h>
#include <unistd.h>

bool UserAccount::isPlausibleName(const QString &name)
{
    if (name.isEmpty() || name.size() > 256)
        return false;
    for (const QChar c : name) {
        const ushort u = c.unicode();
        if (u < 0x20 || u == 0x7F || (u >= 0x80 && u < 0xA0) || c == QLatin1Char('/')
            || c == QLatin1Char(':'))
            return false;
    }
    return true;
}

bool UserAccount::lookup(const QString &name, UserAccount *account, QString *error)
{
    const auto bail = [error](const QString &text) {
        if (error)
            *error = text;
        return false;
    };
    if (!isPlausibleName(name))
        return bail(QStringLiteral("invalid user name"));

    const QByteArray requested = name.toLocal8Bit();
    struct passwd    pwd {};
    struct passwd   *result = nullptr;
    QByteArray       scratch(16384, Qt::Uninitialized);
    int              rc = 0;
    while ((rc = ::getpwnam_r(requested.constData(), &pwd, scratch.data(), size_t(scratch.size()),
                              &result)) == ERANGE
           && scratch.size() < (1 << 20)) {
        scratch.resize(scratch.size() * 2);
    }
    if (rc != 0 || !result)
        return bail(QStringLiteral("unknown user"));

    UserAccount out;
    out.name = QByteArray(pwd.pw_name);
    out.uid = pwd.pw_uid;
    out.gid = pwd.pw_gid;
    out.home = pwd.pw_dir && *pwd.pw_dir ? QByteArray(pwd.pw_dir) : QByteArray("/");
    out.shell = pwd.pw_shell ? QByteArray(pwd.pw_shell) : QByteArray();

    // A name service that maps "ALICE" to "alice" would otherwise let the
    // policy, PAM and the shell disagree about who logs in.
    if (out.name != requested)
        return bail(QStringLiteral("account name does not match"));

    int ngroups = 64;
    out.groups.resize(ngroups);
    if (::getgrouplist(out.name.constData(), out.gid, out.groups.data(), &ngroups) < 0) {
        if (ngroups <= 0 || ngroups > 65536)
            return bail(QStringLiteral("cannot list the groups of the account"));
        out.groups.resize(ngroups);
        if (::getgrouplist(out.name.constData(), out.gid, out.groups.data(), &ngroups) < 0)
            return bail(QStringLiteral("cannot list the groups of the account"));
    }
    out.groups.resize(qMax(1, ngroups));
    if (ngroups <= 0)
        out.groups[0] = out.gid;

    *account = out;
    return true;
}

bool UserAccount::hasLoginShell() const
{
    // An empty shell field means /bin/sh, by long-standing convention.
    return !shell.endsWith("nologin") && !shell.endsWith("/false");
}
