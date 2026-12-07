#pragma once

#include <QString>
#include <QStringList>

struct AgentConfig {
    QString     pamService = QStringLiteral("bterm");
    QString     hostKeyPath = QStringLiteral("/var/lib/bterm/host_key");
    QString     adapterAddress;                 // empty: first adapter
    QString     alias;                          // empty: derived from hostname
    QStringList allowedUsers;                   // empty: policy below applies
    bool        allowRoot = false;
    bool        allowUnpaired = false;          // never on a deployed box
    bool        keepDiscoveryOff = true;        // an inquiring adapter is unreachable
    bool        allowUpload = true;             // PC -> box file transfer
    bool        hideUsers = false;              // do not offer the account list
    int         minUid = 1000;
    int         maxSessions = 4;
    int         authAttempts = 3;
    bool        verbose = false;
};
