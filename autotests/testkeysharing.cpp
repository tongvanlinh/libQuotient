// SPDX-License-Identifier: LGPL-2.1-or-later

#include <Quotient/connection_p.h>
#include <Quotient/connectiondata.h>
#include <Quotient/database.h>
#include <Quotient/e2ee/qolmaccount.h>
#include <Quotient/e2ee/qolmoutboundsession.h>

#include <QtCore/QJsonDocument>
#include <QtCore/QStandardPaths>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QtTest>

using namespace Quotient;
using namespace Qt::StringLiterals;

namespace {
class FakeHomeserver : public QTcpServer {
public:
    QJsonObject claimedKeys;

    FakeHomeserver()
    {
        connect(this, &QTcpServer::newConnection, this, [this] {
            auto* socket = nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, this,
                    [this, socket] { respond(socket); });
        });
    }

private:
    void respond(QTcpSocket* socket)
    {
        const auto request = socket->peek(socket->bytesAvailable());
        const auto headersEnd = request.indexOf("\r\n\r\n");
        if (headersEnd < 0)
            return;
        qsizetype bodyLength = 0;
        for (const auto& line : request.left(headersEnd).split('\n'))
            if (line.toLower().startsWith("content-length:"))
                bodyLength = line.mid(15).trimmed().toLongLong();
        if (request.size() < headersEnd + 4 + bodyLength)
            return;
        socket->readAll();

        QJsonObject response;
        const auto requestLine = request.left(request.indexOf('\r'));
        if (requestLine.contains("/keys/claim"))
            response = { { "one_time_keys"_L1, claimedKeys } };
        else if (requestLine.contains("/login"))
            response = { { "flows"_L1, QJsonArray() } };

        const auto body = QJsonDocument(response).toJson(QJsonDocument::Compact);
        socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                      "Connection: close\r\nContent-Length: "
                      + QByteArray::number(body.size()) + "\r\n\r\n" + body);
        socket->disconnectFromHost();
    }
};

QJsonObject signedOneTimeKey(QOlmAccount& account)
{
    account.generateOneTimeKeys(1);
    const auto keys = account.signOneTimeKeys(account.oneTimeKeys());
    QJsonObject json;
    for (const auto& [keyId, key] : keys.asKeyValueRange())
        json.insert(keyId, std::get<SignedOneTimeKey>(key).toJson());
    return json;
}
}

class TestKeySharing : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void initTestCase() { QStandardPaths::setTestModeEnabled(true); }

    void skippedDeviceIsNotRecordedAsHavingTheKey()
    {
        const auto carol = u"@carol:example.org"_s;
        const auto bob = u"@bob:example.org"_s;
        const auto carolDevice = u"CAROLDEVICE"_s;
        const auto bobDevice = u"BOBDEVICE"_s;
        const auto roomId = u"!room:example.org"_s;

        QOlmAccount carolAccount(carol, carolDevice);
        carolAccount.setupNewAccount();
        QOlmAccount bobAccount(bob, bobDevice);
        bobAccount.setupNewAccount();
        QOlmAccount bobPreviousAccount(bob, bobDevice);
        bobPreviousAccount.setupNewAccount();

        FakeHomeserver server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        server.claimedKeys = {
            { carol, QJsonObject{ { carolDevice, signedOneTimeKey(carolAccount) } } },
            { bob, QJsonObject{ { bobDevice, signedOneTimeKey(bobPreviousAccount) } } }
        };

        std::unique_ptr<Connection> connection{ Connection::makeMockConnection(
            u"@alice:example.org"_s, true) };
        connection->setHomeserver(
            QUrl(u"http://127.0.0.1:%1"_s.arg(server.serverPort())));
        connection->d->data->setIdentity(u"@alice:example.org"_s, u"ALICEDEVICE"_s,
                                         "test-token");
        auto& deviceKeys = connection->d->encryptionData->deviceKeys;
        deviceKeys[carol][carolDevice] = carolAccount.deviceKeys();
        deviceKeys[bob][bobDevice] = bobAccount.deviceKeys();

        const QMultiHash<QString, QString> devices{ { carol, carolDevice },
                                                    { bob, bobDevice } };
        const QOlmOutboundGroupSession session;
        connection->sendSessionKeyToDevices(roomId, session, devices);

        const auto waiting = [&] {
            return connection->database()->devicesWithoutKey(roomId, devices,
                                                             session.sessionId());
        };
        QTRY_VERIFY(!waiting().contains(carol, carolDevice));
        QVERIFY(waiting().contains(bob, bobDevice));
    }
};

QTEST_GUILESS_MAIN(TestKeySharing)
#include "testkeysharing.moc"
