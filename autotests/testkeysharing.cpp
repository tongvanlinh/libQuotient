// SPDX-License-Identifier: LGPL-2.1-or-later

#include <Quotient/connection_p.h>
#include <Quotient/connectiondata.h>
#include <Quotient/database.h>
#include <Quotient/e2ee/qolmaccount.h>
#include <Quotient/e2ee/qolminboundsession.h>
#include <Quotient/e2ee/qolmoutboundsession.h>
#include <Quotient/e2ee/qolmsession.h>
#include <Quotient/events/roommessageevent.h>
#include <Quotient/room.h>
#include <Quotient/syncdata.h>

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

void deliverRoomKey(Connection* connection, QOlmAccount& sender,
                    QOlmAccount& recipient, const QString& senderId,
                    const QString& roomId,
                    const QOlmOutboundGroupSession& group,
                    const QByteArray& sessionKey, QJsonObject sync,
                    const std::function<void(SyncData&&)>& consume)
{
    recipient.generateOneTimeKeys(1);
    const auto oneTimeKey =
        recipient.oneTimeKeys().curve25519().constBegin().value();
    const auto recipientKeys = recipient.identityKeys();
    const auto session =
        sender.createOutboundSession(recipientKeys.curve25519.toLatin1(),
                                     oneTimeKey.toLatin1());
    const QJsonObject payload{
        { "type"_L1, "m.room_key"_L1 },
        { "content"_L1,
          QJsonObject{ { "algorithm"_L1, "m.megolm.v1.aes-sha2"_L1 },
                       { "room_id"_L1, roomId },
                       { "session_id"_L1, QString::fromLatin1(group.sessionId()) },
                       { "session_key"_L1, QString::fromLatin1(sessionKey) } } },
        { "sender"_L1, senderId },
        { "keys"_L1,
          QJsonObject{ { "ed25519"_L1, sender.identityKeys().ed25519 } } },
        { "recipient"_L1, connection->userId() },
        { "recipient_keys"_L1,
          QJsonObject{ { "ed25519"_L1, recipientKeys.ed25519 } } }
    };
    const auto message = session->encrypt(
        QJsonDocument(payload).toJson(QJsonDocument::Compact));
    const QJsonObject toDeviceEvent{
        { "type"_L1, "m.room.encrypted"_L1 },
        { "sender"_L1, senderId },
        { "content"_L1,
          QJsonObject{
              { "algorithm"_L1, "m.olm.v1.curve25519-aes-sha2"_L1 },
              { "sender_key"_L1, sender.identityKeys().curve25519 },
              { "ciphertext"_L1,
                QJsonObject{ { recipientKeys.curve25519,
                               QJsonObject{ { "type"_L1, message.type() },
                                            { "body"_L1, QString::fromLatin1(message) } } } } } } }
    };
    sync.insert("to_device"_L1,
                QJsonObject{ { "events"_L1, QJsonArray{ toDeviceEvent } } });
    sync.insert("device_one_time_keys_count"_L1,
                QJsonObject{ { "signed_curve25519"_L1, 100 } });
    SyncData data;
    data.parseJson(sync);
    consume(std::move(data));
}

QJsonObject joinedRoom(const QString& roomId, const QJsonArray& timeline = {})
{
    const QJsonObject encryption{
        { "type"_L1, "m.room.encryption"_L1 },
        { "state_key"_L1, ""_L1 },
        { "sender"_L1, "@bob:example.org"_L1 },
        { "event_id"_L1, "$encryption"_L1 },
        { "content"_L1,
          QJsonObject{ { "algorithm"_L1, "m.megolm.v1.aes-sha2"_L1 } } }
    };
    const QJsonObject room{
        { "state"_L1, QJsonObject{ { "events"_L1, QJsonArray{ encryption } } } },
        { "timeline"_L1, QJsonObject{ { "events"_L1, timeline } } }
    };
    return { { "next_batch"_L1, "s1"_L1 },
             { "rooms"_L1,
               QJsonObject{ { "join"_L1, QJsonObject{ { roomId, room } } } } } };
}

QJsonObject encryptedMessage(const QOlmOutboundGroupSession& group,
                             const QString& senderId, const QString& roomId)
{
    const QJsonObject message{
        { "type"_L1, "m.room.message"_L1 },
        { "room_id"_L1, roomId },
        { "content"_L1, QJsonObject{ { "msgtype"_L1, "m.text"_L1 },
                                     { "body"_L1, "hello"_L1 } } }
    };
    return { { "type"_L1, "m.room.encrypted"_L1 },
             { "sender"_L1, senderId },
             { "event_id"_L1, "$message"_L1 },
             { "origin_server_ts"_L1, 1 },
             { "content"_L1,
               QJsonObject{
                   { "algorithm"_L1, "m.megolm.v1.aes-sha2"_L1 },
                   { "session_id"_L1, QString::fromLatin1(group.sessionId()) },
                   { "ciphertext"_L1,
                     QString::fromLatin1(group.encrypt(
                         QJsonDocument(message).toJson(QJsonDocument::Compact))) } } } };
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

    void roomKeyIsKeptWhenItArrivesBeforeItsRoom_data()
    {
        QTest::addColumn<bool>("roomAlreadyLoaded");
        QTest::newRow("room already loaded") << true;
        QTest::newRow("first sync after restart") << false;
    }

    void roomKeyIsKeptWhenItArrivesBeforeItsRoom()
    {
        QFETCH(bool, roomAlreadyLoaded);
        const auto bob = u"@bob:example.org"_s;
        const auto bobDevice = u"BOBDEVICE"_s;
        const auto roomId = u"!room:example.org"_s;

        std::unique_ptr<Connection> connection{ Connection::makeMockConnection(
            u"@alice:example.org"_s, true) };
        auto& encryptionData = *connection->d->encryptionData;

        QOlmAccount bobAccount(bob, bobDevice);
        bobAccount.setupNewAccount();
        encryptionData.deviceKeys[bob][bobDevice] = bobAccount.deviceKeys();
        auto query = connection->database()->prepareQuery(
            u"INSERT INTO tracked_devices(matrixId, deviceId, curveKey, edKey) VALUES(:matrixId, :deviceId, :curveKey, :edKey);"_s);
        query.bindValue(u":matrixId"_s, bob);
        query.bindValue(u":deviceId"_s, bobDevice);
        query.bindValue(u":curveKey"_s, bobAccount.identityKeys().curve25519);
        query.bindValue(u":edKey"_s, bobAccount.identityKeys().ed25519);
        connection->database()->execute(query);

        if (roomAlreadyLoaded) {
            SyncData data;
            data.parseJson(joinedRoom(roomId));
            connection->onSyncSuccess(std::move(data));
        }

        const QOlmOutboundGroupSession group;
        const auto sessionKey = group.sessionKey();
        const auto message = encryptedMessage(group, bob, roomId);
        deliverRoomKey(connection.get(), bobAccount, encryptionData.olmAccount,
                       bob, roomId, group, sessionKey,
                       joinedRoom(roomId, QJsonArray{ message }),
                       [&](SyncData&& data) {
                           connection->onSyncSuccess(std::move(data));
                       });

        const auto* room = connection->room(roomId);
        QVERIFY(room);
        QTRY_VERIFY(!room->messageEvents().empty());
        const auto* decrypted =
            room->messageEvents().back().viewAs<RoomMessageEvent>();
        QVERIFY(decrypted);
        QCOMPARE(decrypted->plainBody(), u"hello"_s);
        const auto sessions =
            connection->database()->loadMegolmSessions(roomId);
        QVERIFY(sessions.contains(group.sessionId()));
    }
};

QTEST_GUILESS_MAIN(TestKeySharing)
#include "testkeysharing.moc"
