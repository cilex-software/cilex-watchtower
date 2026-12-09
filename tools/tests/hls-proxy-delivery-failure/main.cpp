#include "HlsProxy.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHash>
#include <QHostAddress>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <functional>

namespace {

struct MockReply {
    int code = 200;
    QByteArray contentType = "application/octet-stream";
    QByteArray body;
    QList<QPair<QByteArray, QByteArray>> headers;
};

class MockUpstream : public QObject
{
    Q_OBJECT
public:
    explicit MockUpstream(QObject *parent = nullptr) : QObject(parent)
    {
        connect(&m_server, &QTcpServer::newConnection, this, &MockUpstream::onConn);
    }

    bool start() { return m_server.listen(QHostAddress::LocalHost, 0); }
    QString baseUrl() const
    {
        return QStringLiteral("http://127.0.0.1:%1").arg(m_server.serverPort());
    }

    std::function<MockReply(const QString &path, int hitCount)> handler;
    QHash<QString, int> hits;

private:
    void onConn()
    {
        while (QTcpSocket *sock = m_server.nextPendingConnection()) {
            connect(sock, &QTcpSocket::readyRead, this, [this, sock]() {
                if (sock->property("done").toBool())
                    return;
                QByteArray buf = sock->property("buf").toByteArray() + sock->readAll();
                sock->setProperty("buf", buf);
                if (!buf.contains("\r\n\r\n"))
                    return;
                sock->setProperty("done", true);
                const QByteArray first = buf.left(buf.indexOf("\r\n"));
                const auto parts = first.split(' ');
                const QString path = parts.size() >= 2 ? QString::fromUtf8(parts.at(1)) : QString();
                const int n = ++hits[path];
                const MockReply r = handler ? handler(path, n) : MockReply{};
                QByteArray resp = "HTTP/1.1 " + QByteArray::number(r.code) + " Test\r\n";
                resp += "Content-Type: " + r.contentType + "\r\n";
                for (const auto &kv : r.headers)
                    resp += kv.first + ": " + kv.second + "\r\n";
                resp += "Content-Length: " + QByteArray::number(r.body.size()) + "\r\n";
                resp += "Connection: close\r\n\r\n";
                resp += r.body;
                sock->write(resp);
                sock->flush();
                sock->disconnectFromHost();
            });
            connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
        }
    }

    QTcpServer m_server;
};

struct RawHttpResponse {
    QByteArray statusLine;
    int code = 0;
    QByteArray body;
};

RawHttpResponse httpGet(int port, const QString &path, int timeoutMs = 4000)
{
    QTcpSocket sock;
    sock.connectToHost(QHostAddress::LocalHost, quint16(port));
    if (!sock.waitForConnected(timeoutMs))
        return {};
    const QByteArray req = "GET " + path.toUtf8() + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    sock.write(req);
    sock.flush();

    QByteArray raw;
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (sock.bytesAvailable() > 0)
            raw += sock.readAll();
        if (sock.state() == QAbstractSocket::UnconnectedState && sock.bytesAvailable() == 0)
            break;
        QTest::qWait(5);
    }
    raw += sock.readAll();

    RawHttpResponse out;
    const int sep = raw.indexOf("\r\n\r\n");
    if (sep < 0)
        return out;
    const QByteArray head = raw.left(sep);
    out.body = raw.mid(sep + 4);
    out.statusLine = head.left(head.indexOf("\r\n"));
    const auto parts = out.statusLine.split(' ');
    if (parts.size() >= 2)
        out.code = parts.at(1).toInt();
    return out;
}

QByteArray fakeTsPacket()
{
    QByteArray pkt(188, '\0');
    pkt[0] = 0x47;
    return pkt;
}

} // namespace

class HlsProxyDeliveryFailureTest : public QObject
{
    Q_OBJECT
private slots:
    void transient503RecoversWithoutFailure()
    {
        MockUpstream up;
        QVERIFY(up.start());
        up.handler = [](const QString &path, int n) -> MockReply {
            if (path.endsWith("/seg/0.ts") && n == 1)
                return {503, "application/json", R"({"detail":"segment is still being prepared"})",
                        {{"Retry-After", "1"}}};
            return {200, "video/mp2t", fakeTsPacket(), {}};
        };

        HlsProxy proxy;
        proxy.init();
        proxy.setRetryPolicyForTest(60, 10, 20);
        proxy.setUpstream(up.baseUrl());
        QSignalSpy failSpy(&proxy, &HlsProxy::playbackDeliveryFailed);

        const auto res = httpGet(proxy.port(), "/review/sessions/11111111-1111-1111-1111-111111111111/seg/0.ts");
        QCOMPARE(res.code, 200);
        QCOMPARE(res.statusLine, QByteArrayLiteral("HTTP/1.1 200 OK"));
        QCOMPARE(res.body, fakeTsPacket());
        QCOMPARE(failSpy.count(), 0);
    }

    void twoConsecutive503SegmentsEmitFailureWithDetailAndReasonPhrase()
    {
        MockUpstream up;
        QVERIFY(up.start());
        up.handler = [](const QString &, int) -> MockReply {
            return {503, "application/json", R"({"detail":"playback filesystem minimum-free gate; retry"})",
                    {{"Retry-After", "5"}}};
        };

        HlsProxy proxy;
        proxy.init();
        proxy.setRetryPolicyForTest(50, 10, 20);
        proxy.setUpstream(up.baseUrl());
        QSignalSpy failSpy(&proxy, &HlsProxy::playbackDeliveryFailed);
        QSignalSpy recSpy(&proxy, &HlsProxy::playbackDeliveryRecovered);

        const QString sid = QStringLiteral("22222222-2222-2222-2222-222222222222");
        const auto r0 = httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/0.ts");
        QCOMPARE(r0.code, 503);
        QCOMPARE(r0.statusLine, QByteArrayLiteral("HTTP/1.1 503 Service Unavailable"));
        QCOMPARE(failSpy.count(), 0);  // 1 segment failure alone does not fault yet

        const auto r1 = httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/1.ts");
        QCOMPARE(r1.code, 503);
        QCOMPARE(failSpy.count(), 1);
        QCOMPARE(failSpy.at(0).at(0).toString(), sid);
        QCOMPARE(failSpy.at(0).at(1).toInt(), 503);
        QCOMPARE(failSpy.at(0).at(2).toString(), QStringLiteral("playback filesystem minimum-free gate; retry"));

        // Recovery clears the fault when upstream returns 200 again.
        up.handler = [](const QString &, int) -> MockReply {
            return {200, "video/mp2t", fakeTsPacket(), {}};
        };
        const auto r2 = httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/2.ts");
        QCOMPARE(r2.code, 200);
        QCOMPARE(recSpy.count(), 1);
        QCOMPARE(recSpy.at(0).at(0).toString(), sid);
    }

    void interleaved200ResetsConsecutiveStreak()
    {
        MockUpstream up;
        QVERIFY(up.start());
        up.handler = [](const QString &path, int) -> MockReply {
            if (path.endsWith("/seg/1.ts"))
                return {200, "video/mp2t", fakeTsPacket(), {}};
            return {503, "application/json", R"({"detail":"segment is still being prepared"})",
                    {{"Retry-After", "5"}}};
        };

        HlsProxy proxy;
        proxy.init();
        proxy.setRetryPolicyForTest(30, 10, 15);
        proxy.setUpstream(up.baseUrl());
        QSignalSpy failSpy(&proxy, &HlsProxy::playbackDeliveryFailed);

        const QString sid = QStringLiteral("33333333-3333-3333-3333-333333333333");
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/0.ts").code, 503);
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/1.ts").code, 200);
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/2.ts").code, 503);
        QCOMPARE(failSpy.count(), 0);
    }

    void gap410AndMosaicSessionsDoNotTripSingleCameraFailure()
    {
        MockUpstream up;
        QVERIFY(up.start());
        up.handler = [](const QString &path, int) -> MockReply {
            if (path.contains("/mosaic-sessions/"))
                return {503, "application/json", R"({"detail":"compositing"})",
                        {{"Retry-After", "5"}}};
            return {410, "application/json", R"({"detail":"fragment is a recording gap"})", {}};
        };

        HlsProxy proxy;
        proxy.init();
        proxy.setRetryPolicyForTest(30, 10, 15);
        proxy.setUpstream(up.baseUrl());
        QSignalSpy failSpy(&proxy, &HlsProxy::playbackDeliveryFailed);

        const QString sid = QStringLiteral("44444444-4444-4444-4444-444444444444");
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/0.ts").code, 410);
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/1.ts").code, 410);
        QCOMPARE(httpGet(proxy.port(), "/review/mosaic-sessions/" + sid + "/seg/0.ts").code, 503);
        QCOMPARE(httpGet(proxy.port(), "/review/mosaic-sessions/" + sid + "/seg/1.ts").code, 503);
        QCOMPARE(failSpy.count(), 0);
    }

    void playlistFailureAndAuthFailureEmitImmediately()
    {
        MockUpstream up;
        QVERIFY(up.start());
        up.handler = [](const QString &path, int) -> MockReply {
            if (path.endsWith(".m3u8"))
                return {404, "application/json", R"({"detail":"session not found or expired"})", {}};
            return {401, "application/json", R"({"code":"not_authenticated","detail":"Authentication required","message":"You are not signed in."})", {}};
        };

        HlsProxy proxy;
        proxy.init();
        proxy.setRetryPolicyForTest(30, 10, 15);
        proxy.setUpstream(up.baseUrl());
        QSignalSpy failSpy(&proxy, &HlsProxy::playbackDeliveryFailed);

        const QString sidA = QStringLiteral("55555555-5555-5555-5555-555555555555");
        const auto pl = httpGet(proxy.port(), "/review/sessions/" + sidA + "/playlist.m3u8");
        QCOMPARE(pl.code, 404);
        QCOMPARE(pl.statusLine, QByteArrayLiteral("HTTP/1.1 404 Not Found"));
        QCOMPARE(failSpy.count(), 1);
        QCOMPARE(failSpy.at(0).at(0).toString(), sidA);
        QCOMPARE(failSpy.at(0).at(1).toInt(), 404);
        QCOMPARE(failSpy.at(0).at(2).toString(), QStringLiteral("session not found or expired"));

        const QString sidB = QStringLiteral("66666666-6666-6666-6666-666666666666");
        const auto auth = httpGet(proxy.port(), "/review/sessions/" + sidB + "/seg/0.ts");
        QCOMPARE(auth.code, 401);
        QCOMPARE(failSpy.count(), 2);
        QCOMPARE(failSpy.at(1).at(0).toString(), sidB);
        QCOMPARE(failSpy.at(1).at(1).toInt(), 401);
        // Prefers `message` over `detail` per ServerMessage contract
        QCOMPARE(failSpy.at(1).at(2).toString(), QStringLiteral("You are not signed in."));
    }

    void abandonedClientSocketDuringRetryDoesNotFault()
    {
        MockUpstream up;
        QVERIFY(up.start());
        up.handler = [](const QString &, int) -> MockReply {
            return {503, "application/json", R"({"detail":"segment is still being prepared"})",
                    {{"Retry-After", "1"}}};
        };

        HlsProxy proxy;
        proxy.init();
        proxy.setRetryPolicyForTest(120, 40, 40);
        proxy.setUpstream(up.baseUrl());
        QSignalSpy failSpy(&proxy, &HlsProxy::playbackDeliveryFailed);

        const QString sid = QStringLiteral("77777777-7777-7777-7777-777777777777");
        for (int i = 0; i < 3; ++i) {
            QTcpSocket sock;
            sock.connectToHost(QHostAddress::LocalHost, quint16(proxy.port()));
            QVERIFY(sock.waitForConnected(1000));
            const QByteArray req = "GET /review/sessions/" + sid.toUtf8() + "/seg/"
                + QByteArray::number(i) + ".ts HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
            sock.write(req);
            sock.flush();
            QTest::qWait(15);
            sock.abort();   // operator scrubbed away before retry fired
            QTest::qWait(60);
        }
        QCOMPARE(failSpy.count(), 0);
    }

    void playlist200BetweenFailingSegmentsDoesNotResetStreak()
    {
        MockUpstream up;
        QVERIFY(up.start());
        const QByteArray m3u8 =
            "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:10\n"
            "#EXTINF:10.0,\nseg/0.ts\n#EXTINF:10.0,\nseg/1.ts\n#EXTINF:10.0,\nseg/2.ts\n#EXT-X-ENDLIST\n";
        up.handler = [m3u8](const QString &path, int) -> MockReply {
            if (path.endsWith(".m3u8"))
                return {200, "application/vnd.apple.mpegurl", m3u8, {}};
            return {503, "application/json", R"({"detail":"segment is still being prepared"})",
                    {{"Retry-After", "5"}}};
        };

        HlsProxy proxy;
        proxy.init();
        proxy.setRetryPolicyForTest(30, 10, 15);
        proxy.setUpstream(up.baseUrl());
        QSignalSpy failSpy(&proxy, &HlsProxy::playbackDeliveryFailed);
        QSignalSpy recSpy(&proxy, &HlsProxy::playbackDeliveryRecovered);

        const QString sid = QStringLiteral("88888888-8888-8888-8888-888888888888");
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/playlist.m3u8").code, 200);
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/0.ts").code, 503);
        // Playlist refetch (e.g. FrameHarvester / AVFoundation / GStreamer retry loop)
        // must NOT clear the segment failure streak.
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/playlist.m3u8").code, 200);
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/1.ts").code, 503);
        QCOMPARE(failSpy.count(), 1);
        QCOMPARE(failSpy.at(0).at(0).toString(), sid);
        QCOMPARE(failSpy.at(0).at(1).toInt(), 503);
        // Another playlist 200 while segments are still broken must NOT emit recovery.
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/playlist.m3u8").code, 200);
        QCOMPARE(recSpy.count(), 0);
    }

    void firstSegment404AndConsecutiveExpired404EmitWhileSingleTail404DoesNot()
    {
        MockUpstream up;
        QVERIFY(up.start());
        up.handler = [](const QString &path, int) -> MockReply {
            if (path.endsWith("/seg/60.ts"))
                return {200, "video/mp2t", fakeTsPacket(), {}};
            return {404, "application/json", R"({"detail":"session not found or expired"})", {}};
        };

        HlsProxy proxy;
        proxy.init();
        proxy.setRetryPolicyForTest(30, 10, 15);
        proxy.setUpstream(up.baseUrl());
        QSignalSpy failSpy(&proxy, &HlsProxy::playbackDeliveryFailed);

        // seg/0.ts 404 faults immediately (no need to walk the rest of the playlist).
        const QString sidA = QStringLiteral("99999999-9999-9999-9999-999999999991");
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sidA + "/seg/0.ts").code, 404);
        QCOMPARE(failSpy.count(), 1);
        QCOMPARE(failSpy.at(0).at(0).toString(), sidA);
        QCOMPARE(failSpy.at(0).at(1).toInt(), 404);
        QCOMPARE(failSpy.at(0).at(2).toString(), QStringLiteral("session not found or expired"));

        // Single stray tail 404 after a 200 segment does NOT false-fault.
        const QString sidB = QStringLiteral("99999999-9999-9999-9999-999999999992");
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sidB + "/seg/60.ts").code, 200);
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sidB + "/seg/61.ts").code, 404);
        QCOMPARE(failSpy.count(), 1);

        // Two consecutive mid-playback 404s (expired session) DO fault.
        const QString sidC = QStringLiteral("99999999-9999-9999-9999-999999999993");
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sidC + "/seg/40.ts").code, 404);
        QCOMPARE(failSpy.count(), 1);
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sidC + "/seg/41.ts").code, 404);
        QCOMPARE(failSpy.count(), 2);
        QCOMPARE(failSpy.at(1).at(0).toString(), sidC);
        QCOMPARE(failSpy.at(1).at(1).toInt(), 404);
    }

    void singleSegmentSession503EmitsFailureBothForwardedAndPrewarmed()
    {
        MockUpstream up;
        QVERIFY(up.start());
        const QByteArray oneSegM3u8 =
            "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:10\n"
            "#EXTINF:10.0,\nseg/0.ts\n#EXT-X-ENDLIST\n";
        up.handler = [oneSegM3u8](const QString &path, int) -> MockReply {
            if (path.endsWith(".m3u8"))
                return {200, "application/vnd.apple.mpegurl", oneSegM3u8, {}};
            return {503, "application/json", R"({"detail":"playback filesystem minimum-free gate; retry"})",
                    {{"Retry-After", "5"}}};
        };

        HlsProxy proxy;
        proxy.init();
        proxy.setRetryPolicyForTest(30, 10, 15);
        proxy.setUpstream(up.baseUrl());
        QSignalSpy failSpy(&proxy, &HlsProxy::playbackDeliveryFailed);

        // Direct playlist forward path
        const QString sidA = QStringLiteral("aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaa1");
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sidA + "/playlist.m3u8").code, 200);
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sidA + "/seg/0.ts").code, 503);
        QCOMPARE(failSpy.count(), 1);
        QCOMPARE(failSpy.at(0).at(0).toString(), sidA);
        QCOMPARE(failSpy.at(0).at(1).toInt(), 503);
        QCOMPARE(failSpy.at(0).at(2).toString(), QStringLiteral("playback filesystem minimum-free gate; retry"));

        // Prewarmed playlist cache path
        const QString sidB = QStringLiteral("aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaa2");
        proxy.prewarmPlaylist("/review/sessions/" + sidB + "/playlist.m3u8");
        QTest::qWait(80);
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sidB + "/playlist.m3u8").code, 200);
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sidB + "/seg/0.ts").code, 503);
        QCOMPARE(failSpy.count(), 2);
        QCOMPARE(failSpy.at(1).at(0).toString(), sidB);
    }

    void faultEmissionDeduplicatesUntilSegmentRecovery()
    {
        MockUpstream up;
        QVERIFY(up.start());
        up.handler = [](const QString &, int) -> MockReply {
            return {503, "application/json", R"({"detail":"segment is still being prepared"})",
                    {{"Retry-After", "5"}}};
        };

        HlsProxy proxy;
        proxy.init();
        proxy.setRetryPolicyForTest(30, 10, 15);
        proxy.setUpstream(up.baseUrl());
        QSignalSpy failSpy(&proxy, &HlsProxy::playbackDeliveryFailed);
        QSignalSpy recSpy(&proxy, &HlsProxy::playbackDeliveryRecovered);

        const QString sid = QStringLiteral("bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb");
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/0.ts").code, 503);
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/1.ts").code, 503);
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/2.ts").code, 503);
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/3.ts").code, 503);
        QCOMPARE(failSpy.count(), 1);

        // Once a segment succeeds again, a later failure streak can fault again.
        up.handler = [](const QString &, int) -> MockReply {
            return {200, "video/mp2t", fakeTsPacket(), {}};
        };
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/4.ts").code, 200);
        QCOMPARE(recSpy.count(), 1);

        up.handler = [](const QString &, int) -> MockReply {
            return {503, "application/json", R"({"detail":"outage again"})", {{"Retry-After", "5"}}};
        };
        // Fetch past kReadAhead=2 so we bypass segments prefetched while seg/4.ts succeeded.
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/10.ts").code, 503);
        QCOMPARE(httpGet(proxy.port(), "/review/sessions/" + sid + "/seg/11.ts").code, 503);
        QCOMPARE(failSpy.count(), 2);
        QCOMPARE(failSpy.at(1).at(2).toString(), QStringLiteral("outage again"));
    }
};

QTEST_MAIN(HlsProxyDeliveryFailureTest)
#include "main.moc"
