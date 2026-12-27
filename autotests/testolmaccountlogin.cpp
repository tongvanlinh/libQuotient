// SPDX-License-Identifier: LGPL-2.1-or-later

#include <Quotient/database.h>
#include <Quotient/e2ee/qolmaccount.h>

#include <QtCore/QStandardPaths>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlQuery>
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>

using namespace Quotient;
using namespace Qt::StringLiterals;

namespace {
const auto TestUser = u"@alice:example.org"_s;
const auto TestDevice = u"REUSEDDEVICE"_s;

PicklingKey picklingKey(char fill)
{
    return PicklingKey::fromByteArray(QByteArray(128, fill));
}

void persist(Database& database, QOlmAccount& account)
{
    QObject::connect(&account, &QOlmAccount::needsSave, &account,
                     [&database, &account] { database.storeOlmAccount(account); });
}
}

class TestOlmAccountLogin : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void initTestCase() { QStandardPaths::setTestModeEnabled(true); }

    void newLoginKeepsIdentityOfReusedDevice()
    {
        Database database(TestUser, TestDevice, picklingKey('a'));
        database.clear();

        QOlmAccount beforeRelogin(TestUser, TestDevice);
        persist(database, beforeRelogin);
        QCOMPARE(database.setupOlmAccountForNewLogin(beforeRelogin),
                 OlmAccountSetup::Created);

        QOlmAccount afterRelogin(TestUser, TestDevice);
        persist(database, afterRelogin);
        const auto account = database.setupOlmAccountForNewLogin(afterRelogin);

        QCOMPARE(afterRelogin.identityKeys().ed25519,
                 beforeRelogin.identityKeys().ed25519);
        QCOMPARE(afterRelogin.identityKeys().curve25519,
                 beforeRelogin.identityKeys().curve25519);
        QCOMPARE(account, OlmAccountSetup::Restored);
    }

    void newLoginReplacesUnreadableAccount()
    {
        QString oldKey;
        {
            Database database(TestUser, TestDevice, picklingKey('a'));
            database.clear();
            QOlmAccount account(TestUser, TestDevice);
            persist(database, account);
            database.setupOlmAccountForNewLogin(account);
            oldKey = account.identityKeys().ed25519;
        }

        Database database(TestUser, TestDevice, picklingKey('b'));
        QOlmAccount replacement(TestUser, TestDevice);
        persist(database, replacement);

        QCOMPARE(database.setupOlmAccountForNewLogin(replacement),
                 OlmAccountSetup::Created);
        QVERIFY(replacement.identityKeys().ed25519 != oldKey);

        QOlmAccount restored(TestUser, TestDevice);
        QCOMPARE(database.setupOlmAccount(restored), OlmAccountSetup::Restored);
        QCOMPARE(restored.identityKeys().ed25519,
                 replacement.identityKeys().ed25519);
    }

    void failedReadDoesNotCreateNewAccount()
    {
        Database database(TestUser, TestDevice, picklingKey('a'));
        database.clear();
        QOlmAccount original(TestUser, TestDevice);
        persist(database, original);
        database.setupOlmAccountForNewLogin(original);
        database.execute(u"PRAGMA busy_timeout = 0;"_s);

        QOlmAccount account(TestUser, TestDevice);
        persist(database, account);
        QSignalSpy newAccountCreated(&account, &QOlmAccount::needsSave);
        {
            auto locker = QSqlDatabase::addDatabase(u"QSQLITE"_s, u"locker"_s);
            locker.setDatabaseName(database.database().databaseName());
            QVERIFY(locker.open());
            QSqlQuery query(locker);
            QVERIFY(query.exec(u"BEGIN EXCLUSIVE;"_s));
            QCOMPARE(database.setupOlmAccountForNewLogin(account),
                     OlmAccountSetup::StorageError);
            QVERIFY(query.exec(u"ROLLBACK;"_s));
        }
        QSqlDatabase::removeDatabase(u"locker"_s);

        QCOMPARE(newAccountCreated.count(), 0);
        QOlmAccount restored(TestUser, TestDevice);
        QCOMPARE(database.setupOlmAccount(restored), OlmAccountSetup::Restored);
        QCOMPARE(restored.identityKeys().ed25519,
                 original.identityKeys().ed25519);
    }
};

QTEST_GUILESS_MAIN(TestOlmAccountLogin)
#include "testolmaccountlogin.moc"
