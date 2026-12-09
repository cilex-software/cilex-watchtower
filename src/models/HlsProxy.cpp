#include "HlsProxy.h"
#include "ServerMessage.h"
#include "StationNam.h"

#include <QRegularExpression>

#include <QAtomicInteger>
#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QFile>
#include <QHostAddress>
#include <QNetworkAccessManager>
#include <QScopeGuard>
#include <QNetworkCookie>
#include <QNetworkCookieJar>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QSharedPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>

class QTcpSocket;
static void writeBody(QTcpSocket *sock, const QByteArray &bytes, bool chunked);   // defined with writeHead

namespace {
// Standard HTTP reason phrase for status lines sent to the local player.
QByteArray httpReasonPhrase(int code)
{
    switch (code) {
    case 200: return QByteArrayLiteral("OK");
    case 400: return QByteArrayLiteral("Bad Request");
    case 401: return QByteArrayLiteral("Unauthorized");
    case 403: return QByteArrayLiteral("Forbidden");
    case 404: return QByteArrayLiteral("Not Found");
    case 410: return QByteArrayLiteral("Gone");
    case 500: return QByteArrayLiteral("Internal Server Error");
    case 502: return QByteArrayLiteral("Bad Gateway");
    case 503: return QByteArrayLiteral("Service Unavailable");
    case 504: return QByteArrayLiteral("Gateway Timeout");
    default:  return code >= 200 && code < 300 ? QByteArrayLiteral("OK") : QByteArrayLiteral("Error");
    }
}
// WT_HLS_LOG=1 — per-request upstream timing on stderr ("WTHLS …"), for
// diagnosing playback/seek latency (segment fetch time, 503 remux retries).
const bool s_hlsLog = qEnvironmentVariableIsSet("WT_HLS_LOG");
// WT_HLS_NO_SINGLEFLIGHT=1 — restore the pre-2026-08-29 behaviour where two
// concurrent requests for the same path each ran their own upstream GET. Exists so
// the fix can be A/B'd against the same 10-run harness on one binary, and as an
// escape hatch if joining ever misbehaves in the field.
const bool s_noSingleFlight = qEnvironmentVariableIsSet("WT_HLS_NO_SINGLEFLIGHT");
// WT_HLS_NO_STREAM=1 — go back to store-and-forward, where a segment is fully
// downloaded before the player receives its first byte. Measured 2026-08-30: CV's
// first byte lands at ~200 ms and the last at ~3,000 ms, and the player used to be
// handed NOTHING until the end — so it idled ~2.8 s over data already in our buffer,
// then decoded in 67 ms. Streaming is why YouTube starts on a slow line and we did
// not. Kept as an escape hatch and as the A/B control on one binary.
const bool s_noStream = qEnvironmentVariableIsSet("WT_HLS_NO_STREAM");
// X-Request-Id — CV echoes ours back unchanged and forwards it to
// playback-service (their letter 2026-08-29, §4). Sent on EVERY upstream request,
// not just when logging, so their side can always join; it costs one header.
// This is what makes the join exact across a retry, which reuses the path and is
// precisely when pairing by path stops working.
QByteArray nextRequestId()
{
    static QAtomicInteger<quint64> seq(0);
    static const QByteArray prefix = QByteArrayLiteral("wt-booth-")
        + QByteArray::number(QCoreApplication::applicationPid()) + '-';
    return prefix + QByteArray::number(seq.fetchAndAddRelaxed(1));
}
// WT_HLS_SLOW_MS=<ms> — TEST ONLY: emulate a DEGRADED backend by holding every
// segment response this long before delivering it (and bypassing the read-ahead
// cache so the delay always bites). Reproduces the "cameras unplugged → backend
// slow → historic playback awfully slow / session teardown blocks the GUI thread"
// conditions, for A/B measuring calendar/playback behaviour. 0 = off (normal).
const int s_slowMs = qEnvironmentVariableIntValue("WT_HLS_SLOW_MS");
// WT_HLS_FIRST_SEG_BYTES=<n> — MEASUREMENT ONLY, off by default, never for a guard.
//
// Measured 2026-08-31: the player waits for ONE COMPLETE segment and then renders
// 216 ms later (join 0.ts 00:32:56.422 -> 0.ts done 00:33:00.946 -> buffered +64 ms
// -> first_frame +216 ms; 1.ts finished AFTER the frame). Review segments are ~30 s
// of video, 6.74 MB mean, and CV serves them in ~58 ms — so 98.9 % of that stage is
// us moving bytes. Time-to-first-frame is therefore set by the SIZE of segment 0.
//
// This hook truncates the body we hand the player to <n> bytes, advertises
// Content-Length: <n>, and aborts the upstream so we stop paying for the tail.
//
// RESULT, 2026-08-31: THE HYPOTHESIS WAS WRONG AND THIS MADE TTFF WORSE. The emulation
// works (mean segment 6,743,466 -> 501,126 bytes; one fetch 4,523 ms -> as low as
// 465 ms) but the segment stage rose to a 6,725 ms median against 3,677 ms for the
// 6.7 MB control. The player buffers by DURATION, not segment count, so short segments
// mean ~5 fetches instead of ~2 — and each fetch carries ~1.5 s of FIXED cost
// (solving the two arms: B ~ 13.5 Mbit/s, O ~ 1.5 s). That overhead, not segment size,
// is what caps time-to-first-frame; see docs/perf/2026-08-31-*.md section 10.
//
// Kept because it is the instrument that produced that finding and will be needed
// again if CV's per-request overhead ever comes down. Confound to remember: abort
// destroys the TCP connection, so this arm pays a handshake per segment where real
// short segments would not — it does not cleanly refute shorter segments, only
// emulating them this way.
//
// NEVER SET ON THE BOOTH: the discarded tail is real footage the guard would lose.
const int s_firstSegBytes = qEnvironmentVariableIntValue("WT_HLS_FIRST_SEG_BYTES");
// WT_HLS_BUFFERED=1 — append "?buffered=1" to upstream SEGMENT fetches.
//
// CV built that parameter on 2026-08-31 specifically so this station can settle one
// question: our segment bodies arrive at 12-15 Mbit/s while their session bodies arrive
// at 31-41 on the same wire in the same minutes. The ONLY structural difference between
// the two responses is that segments are chunked Transfer-Encoding and sessions are a
// Content-Length Response. `?buffered=1` returns identical bytes with a Content-Length,
// so a paired fetch isolates the framing and nothing else — same route, same auth, same
// upstream, same object.
//
// It has to be measured over a real link: on CV's loopback the two are
// indistinguishable warm (0.031 vs 0.041 s), which is why they asked us rather than
// answering it themselves.
const bool s_buffered = qEnvironmentVariableIsSet("WT_HLS_BUFFERED");
// WT_HLS_SLOW_EVERY=<n> — TEST ONLY: with WT_HLS_SLOW_MS, hold only every Nth
// segment (default 1 = every). N>1 emulates a backend that mostly serves but
// intermittently stalls (the real degraded condition): playback still advances,
// so the full soak flow (seeks/exports/drawer grabs) keeps running WITH a starved
// in-flight read usually present — the GUI-wedge repro cocktail.
const int s_slowEvery = qMax(1, qEnvironmentVariableIntValue("WT_HLS_SLOW_EVERY"));

// Upstream idle-timeout (ms). QNetworkRequest::setTransferTimeout aborts a reply
// that transfers NO bytes for this long (it resets on each byte, so a slow-but-
// progressing fetch is never aborted). Without it, forward()/startPrefetch() have
// no bound: on Windows under heavy-day seekFar re-open churn, an upstream segment/
// playlist GET can occasionally hang with no response — and because the loopback
// socket is only written from that reply's finished handler, the socket (and the
// FFmpeg demuxer blocked reading it in avformat_open_input) hangs until Qt's avio
// interrupt fires ("Immediate exit requested"), permanently wedging playback with
// no recovery (verified: cdb showed the proxy event loop ALIVE with pending
// replies; docs/perf/2026-07-10-windows-fsoak-proxy-wedge.md). Bounding the fetch
// turns a hung upstream into a fast 502 → the demuxer's own segment-retry re-asks,
// and the stuck reply/socket/inflight entry is reclaimed. WT_HLS_UPSTREAM_TIMEOUT_MS
// overrides (0 disables). 10 s clears genuine hangs while tolerating cold-tier
// remux (which returns 503s promptly, handled by the retry loop, not this timeout).
const int s_upstreamTimeoutMs = []{
    const int v = qEnvironmentVariableIntValue("WT_HLS_UPSTREAM_TIMEOUT_MS");
    return v != 0 ? v : 10000;
}();
}

HlsProxy::HlsProxy(QObject *parent)
    : QObject(parent)
{
    // Nothing here: the NAM, the QTcpServer and every accepted socket must be created on the proxy's OWN
    // thread (see init()), never on the GUI thread — that is the whole point of the move-to-thread.
}

void HlsProxy::init()
{
    if (m_nam)
        return;                                // already initialised
    m_nam = new StationNam(this);              // the proxy's own, thread-affine manager
    m_prefetchNam = new StationNam(this);      // speculative traffic, separate 6-connection budget
    for (int i = 0; i < kLivePool; ++i)
        m_livePool.append(new StationNam(this));
    m_server = new QTcpServer(this);
    connect(m_server, &QTcpServer::newConnection, this, &HlsProxy::onNewConnection);
    m_server->listen(QHostAddress::LocalHost, 0);
    m_port.store(m_server->serverPort());
    // WT_PROXY_STATS=1 — periodic dump of the proxy's live internals, to localize the per-open RSS leak.
    if (qEnvironmentVariableIsSet("WT_PROXY_STATS")) {
        auto *t = new QTimer(this);
        connect(t, &QTimer::timeout, this, [this]() {
            qInfo("[PROXYSTATS] cacheN=%lld cacheMB=%lld inflight=%lld sockets=%lld replies=%lld",
                  (long long)m_segCache.size(), (long long)(m_segBytes / 1048576),
                  (long long)m_inflight.size(),
                  (long long)m_server->findChildren<QTcpSocket *>().size(),
                  (long long)m_nam->findChildren<QNetworkReply *>().size());
        });
        t->start(3000);
    }
}

void HlsProxy::setAuthToken(const QString &token)
{
    if (!m_nam || token.isEmpty())
        return;                                // pushed again on (re)login
    QNetworkCookie cookie("access_token", token.toUtf8());
    m_nam->cookieJar()->setCookiesFromUrl({cookie}, QUrl(m_upstream));
    if (m_prefetchNam) m_prefetchNam->cookieJar()->setCookiesFromUrl({cookie}, QUrl(m_upstream));
    for (auto *nam : m_livePool)
        nam->cookieJar()->setCookiesFromUrl({cookie}, QUrl(m_upstream));
}

QString HlsProxy::localBase() const
{
    return QStringLiteral("http://127.0.0.1:%1").arg(m_port.load());
}

void HlsProxy::onNewConnection()
{
    while (QTcpSocket *sock = m_server->nextPendingConnection()) {
        connect(sock, &QTcpSocket::readyRead, this, [this, sock]() {
            if (sock->property("served").toBool())
                return;                            // request already dispatched
            QByteArray data = sock->property("hdr").toByteArray();
            data += sock->readAll();
            sock->setProperty("hdr", data);
            if (!data.contains("\r\n\r\n"))
                return;                            // headers not complete yet
            const QByteArray firstLine = data.left(data.indexOf("\r\n"));
            const auto parts = firstLine.split(' ');
            if (parts.size() < 2) {
                sock->disconnectFromHost();
                return;
            }
            sock->setProperty("served", true);
            sock->setProperty("head", parts.at(0) == "HEAD");
            serveRequest(sock, QString::fromUtf8(parts.at(1)));
        });
        connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
    }
}

void HlsProxy::serveRequest(QTcpSocket *sock, const QString &path)
{
    // Live passthrough for the remote-live transport (CV letter 2026-09-07):
    //   /live/stream.m3u8?src=<name>        HLS master   -> /streams/live/stream.m3u8?src=
    //   /live/hls/playlist.m3u8?<q>         HLS media    -> /streams/live/hls/playlist.m3u8?
    //   /live/hls/segment.ts?<q>            HLS segment  -> /streams/live/hls/segment.ts?
    //   /live/stream.mp4?src=<name>         fMP4 (kept for FFmpeg-backend platforms)
    // HLS is the rung the client actually plays: macOS's Qt uses the AVFoundation
    // ("darwin") media backend, which cannot play a never-ending progressive fMP4 —
    // measured 2026-09-11: QMediaPlayer sat in Loading for 25 s without issuing one
    // HTTP request — but plays HLS natively (it is what playback already uses through
    // this proxy). Playlists pass through UNMODIFIED: go2rtc writes relative
    // references, which the player resolves under /live/ and /live/hls/ and which
    // land back here. Strict charset: this path rides the operator's session cookie,
    // so it gets the same confused-deputy caution as /review/ below.
    {
        static const QRegularExpression liveRe(QStringLiteral(
            R"(^/live/(stream\.(?:m3u8|mp4)\?src=[A-Za-z0-9_.\-]{1,128}|hls/(?:playlist\.m3u8|segment\.ts)\?[A-Za-z0-9_.\-=&%]{1,256})$)"));
        if (liveRe.match(path).hasMatch()) {
            forwardLive(sock, QStringLiteral("/streams") + path);
            return;
        }
    }
    // Only GET is needed for HLS; reject anything that escapes /review/.
    if (!path.startsWith(QLatin1String("/review/"))) {
        writeResponse(sock, 404, "text/plain", "not found");
        return;
    }
    // The path is concatenated straight onto the upstream URL and carries the
    // operator's session cookie, so a local process could ride it as a confused
    // deputy: "/review/../admin/..." passes the prefix check above. Reject any
    // dot-segment, and anything the upstream parser could reinterpret
    // (encoded slashes/dots, a second scheme). Both audits flagged this
    // 2026-09-03; the proxy only ever needs plain /review/<uuid>/<file> paths.
    {
        const QString lower = path.toLower();
        const bool bad = path.contains(QLatin1String("/../")) || path.endsWith(QLatin1String("/.."))
                      || path.contains(QLatin1String("/./"))  || lower.contains(QLatin1String("%2e"))
                      || lower.contains(QLatin1String("%2f")) || path.contains(QLatin1String("//"), Qt::CaseSensitive)
                      || path.contains(QLatin1String("://"))  || path.contains(QLatin1Char('\\'));
        if (bad) {
            qWarning("[WT-HLS] rejected suspicious proxy path (%d chars)", int(path.size()));
            writeResponse(sock, 400, "text/plain", "bad path");
            return;
        }
    }
    // A prewarmed playlist is answered from memory. This is the request that blocks
    // Qt's GUI thread inside setSource, so every millisecond saved here is a
    // millisecond the whole UI is not frozen.
    if (path.endsWith(QLatin1String(".m3u8"))) {
        auto pit = m_plCache.constFind(path);
        if (pit != m_plCache.constEnd()) {
            if (QDateTime::currentMSecsSinceEpoch() - pit->atMs <= kPlTtlMs) {
                if (s_hlsLog)
                    qInfo().noquote() << QStringLiteral("WTHLS prewarm-hit %1").arg(path.section(QLatin1Char('/'), -2));
                writeResponse(sock, 200, pit->ct, pit->body);
                noteDeliveryOutcome(path, 200, {}, true);
                return;
            }
            m_plCache.remove(path);              // stale: a cold render re-writes the playlist
        }
    }
    if (isSegmentPath(path) && s_slowMs == 0) {
        // Kick read-ahead in parallel with serving this one, so the demuxer's
        // next (serial) request lands in cache instead of a fresh cold fetch.
        // (Bypassed under WT_HLS_SLOW_MS so the emulated backend delay always bites.)
        //
        // EXCEPT FOR A SESSION'S FIRST SEGMENT, which is the one a guard is waiting on
        // for their first frame. kReadAhead=2 means two MORE 6.7 MB fetches start
        // alongside it on this same QNetworkAccessManager — 13.4 MB racing the 6.7 MB
        // the player actually needs, over a ~13.5 Mbit/s link.
        //
        // Measured 2026-08-31, WT_NO_PREFETCH A/B, 4 interleaved launches:
        //     prefetch ON    mean hdr 1121 / 796 ms   mean segment fetch 4777 / 4910 ms
        //     prefetch OFF   mean hdr  440 /  94 ms   mean segment fetch 2258 / 1942 ms
        // i.e. read-ahead was inflating our own time-to-headers ~3.6x and the whole
        // fetch ~2.3x. Part of the "1.5 s per request" I had been attributing to CV
        // was this, queued inside our own NAM before the request ever left the box.
        //
        // Only the FIRST segment is skipped, so the mid-session behaviour the
        // "DO NOT SERIALISE" note above measured (target + successor overlapping on a
        // cold seek) is untouched — from the second segment on, read-ahead runs exactly
        // as before. WT_PREFETCH_AT_OPEN=1 restores the old unconditional behaviour.
        static const bool prefetchAtOpen = qEnvironmentVariableIsSet("WT_PREFETCH_AT_OPEN");
        const QString sess = sessionKey(path);
        if (prefetchAtOpen || sess.isEmpty() || m_seededSessions.contains(sess))
            prefetchAround(path);
        else if (s_hlsLog)
            qInfo().noquote() << QStringLiteral("WTHLS prefetch-hold first-seg ")
                                 + path.section(QLatin1Char('/'), -3);
        if (!sess.isEmpty())
            m_seededSessions.insert(sess);
        if (cacheServe(sock, path))
            return;
    }
    forward(sock, path, 0);
}

bool HlsProxy::isSegmentPath(const QString &path)
{
    return path.endsWith(QLatin1String(".ts"));
}

// The session a segment belongs to. Paths look like
// ".../<session-uuid>/seg/<n>.ts" (and playlists ".../sessions/<uuid>/playlist.m3u8"),
// so the segment's session is the component two above the file. Empty when the shape
// is unfamiliar, which callers treat as "cannot tell" and fall back to old behaviour
// rather than silently changing it.
QString HlsProxy::sessionKey(const QString &path)
{
    const QStringList parts = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    const int segIdx = parts.lastIndexOf(QLatin1String("seg"));
    if (segIdx > 0)
        return parts.at(segIdx - 1);
    return QString();
}

QString HlsProxy::reviewSessionId(const QString &path)
{
    const QString clean = path.section(QLatin1Char('?'), 0, 0);
    const QStringList parts = clean.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (parts.size() == 4 && parts.at(0) == QLatin1String("review")
            && parts.at(1) == QLatin1String("sessions")
            && parts.at(3).endsWith(QLatin1String(".m3u8"))) {
        return parts.at(2);
    }
    if (parts.size() == 5 && parts.at(0) == QLatin1String("review")
            && parts.at(1) == QLatin1String("sessions")
            && parts.at(3) == QLatin1String("seg")
            && parts.at(4).endsWith(QLatin1String(".ts"))) {
        return parts.at(2);
    }
    return QString();
}

QString HlsProxy::extractErrorDetail(const QByteArray &body)
{
    const QString jsonMsg = wt::serverMessage(body).trimmed();
    if (!jsonMsg.isEmpty())
        return jsonMsg.left(200);
    const QString plain = QString::fromUtf8(body).simplified();
    if (plain.isEmpty() || plain.startsWith(QLatin1Char('<')))
        return QString();
    return plain.left(200);
}

void HlsProxy::recordPlaylistSegCount(const QString &path, const QByteArray &rewrittenPlaylist)
{
    const QString sid = reviewSessionId(path);
    if (sid.isEmpty() || isSegmentPath(path))
        return;
    int segs = 0;
    const QList<QByteArray> lines = rewrittenPlaylist.split('\n');
    for (const QByteArray &line : lines) {
        const QByteArray t = line.trimmed();
        if (t.isEmpty() || t.startsWith('#'))
            continue;
        const int q = t.indexOf('?');
        const QByteArray clean = q >= 0 ? t.left(q) : t;
        if (clean.endsWith(".ts"))
            ++segs;
    }
    if (m_sessionSegCount.size() > 64)
        m_sessionSegCount.clear();
    m_sessionSegCount.insert(sid, segs);
}

void HlsProxy::cancelPrefetchesForSession(const QString &sid)
{
    if (sid.isEmpty() || m_prefetchReplies.isEmpty())
        return;
    const QString needle = QStringLiteral("/review/sessions/") + sid + QLatin1Char('/');
    const auto replies = m_prefetchReplies;      // abort() re-enters finished → mutates the hash
    int n = 0;
    for (auto it = replies.constBegin(); it != replies.constEnd(); ++it) {
        if (it.key().startsWith(needle)) {
            if (it.value()) it.value()->abort();
            m_prefetchReplies.remove(it.key());
            m_inflight.remove(it.key());
            ++n;
        }
    }
    if (s_hlsLog && n > 0)
        qInfo().noquote() << QStringLiteral("WTHLS prefetch-cancel n=%1 sid=%2 (delivery failed)")
                                 .arg(n).arg(sid.left(8));
}

void HlsProxy::noteDeliveryOutcome(const QString &path, int code, const QByteArray &body, bool hadReceiver)
{
    const QString sid = reviewSessionId(path);
    if (sid.isEmpty())
        return;
    if (code == 200) {
        // Only a 200 on an actual media segment proves segment delivery works.
        // A playlist refetch (200 from in-memory manifest) between failing
        // segments must NOT reset the consecutive segment failure streak or
        // falsely mark a faulted session recovered.
        if (isSegmentPath(path)) {
            m_sessionSegFailures.remove(sid);
            if (m_sessionFaulted.remove(sid))
                emit playbackDeliveryRecovered(sid);
        }
        return;
    }
    // Only count terminal failures that actually answered a connected player
    // socket — a closed socket means the operator scrubbed or switched away.
    if (!hadReceiver)
        return;
    const QString detail = extractErrorDetail(body);
    if (isSegmentPath(path)) {
        // 410 = recording gap (expected on gappy timelines, not a service fault).
        if (code == 410)
            return;
        // seg/0.ts 404 or auth denials (401/403) fail immediately. Consecutive
        // 404s (e.g. session expired mid-playback) and server/transport errors
        // (5xx/0) fault once they hit the session limit (1 for single-segment
        // playlists, 2 for multi-segment playlists so a single tail 404 or one
        // transient bad segment does not abort healthy playback).
        const QString file = path.section(QLatin1Char('?'), 0, 0).section(QLatin1Char('/'), -1);
        const bool isFirstSeg404 = (code == 404 && file == QLatin1String("0.ts"));
        const bool isNotFound = (code == 404);
        const bool isAuthFailure = (code == 401 || code == 403);
        const bool isServerFailure = (code >= 500 || code == 0);
        if (!isNotFound && !isAuthFailure && !isServerFailure)
            return;
        if (m_sessionSegFailures.size() > 64)
            m_sessionSegFailures.clear();
        if (m_sessionFaulted.size() > 64)
            m_sessionFaulted.clear();
        const int count = ++m_sessionSegFailures[sid];
        const int limit = (m_sessionSegCount.value(sid, 0) == 1) ? 1 : kConsecutiveSegFailureLimit;
        if (isAuthFailure || isFirstSeg404 || count >= limit) {
            if (!m_sessionFaulted.contains(sid)) {
                m_sessionFaulted.insert(sid);
                cancelPrefetchesForSession(sid);
                emit playbackDeliveryFailed(sid, code, detail);
            }
        }
        return;
    }
    // Playlist fetch (.m3u8) failed terminally — playback cannot start at all.
    if (code >= 400 || code == 0) {
        if (m_sessionFaulted.size() > 64)
            m_sessionFaulted.clear();
        if (!m_sessionFaulted.contains(sid)) {
            m_sessionFaulted.insert(sid);
            cancelPrefetchesForSession(sid);
            emit playbackDeliveryFailed(sid, code, detail);
        }
    }
}

bool HlsProxy::cacheServe(QTcpSocket *sock, const QString &path)
{
    auto it = m_segCache.find(path);
    if (it == m_segCache.end())
        return false;
    m_segOrder.removeOne(path);      // touch → most-recently-used
    m_segOrder.append(path);
    if (s_hlsLog)
        qInfo().noquote() << QStringLiteral("WTHLS cache=1 %1").arg(path.section(QLatin1Char('/'), -1));
    writeResponse(sock, 200, it->ct.isEmpty() ? QByteArrayLiteral("video/mp2t") : it->ct, it->body);
    noteDeliveryOutcome(path, 200, {}, true);
    return true;
}

void HlsProxy::cachePut(const QString &path, const QByteArray &body, const QByteArray &ct)
{
    if (body.isEmpty())
        return;
    if (qEnvironmentVariableIsSet("WT_DUMP_SEG") && path.endsWith(QLatin1String(".ts"))) {   // capture real segments
        const QString base = path.mid(path.lastIndexOf(QLatin1Char('/')) + 1);
        QFile f(QStringLiteral("/tmp/realseg/") + base);
        if (!f.exists() && f.open(QIODevice::WriteOnly)) { f.write(body); f.close(); }
    }
    auto it = m_segCache.find(path);
    if (it != m_segCache.end()) {
        m_segBytes -= it->body.size();
        m_segOrder.removeOne(path);
    }
    m_segCache.insert(path, CachedSeg{body, ct});
    m_segOrder.append(path);
    m_segBytes += body.size();
    // Evict oldest until under budget (keep at least the just-added entry).
    while (m_segBytes > kCacheBudget && m_segOrder.size() > 1) {
        const QString old = m_segOrder.takeFirst();
        auto oi = m_segCache.find(old);
        if (oi != m_segCache.end()) {
            m_segBytes -= oi->body.size();
            m_segCache.erase(oi);
        }
    }
}

// Prefetch the next kReadAhead segments after `path` (.../<n>.ts) into cache.
//
// MEASURED LATENCY PROPERTY — DO NOT SERIALISE (CV cold-offset thread, closed
// 2026-07-12, reply3). Each prefetch is an INDEPENDENT async QNetworkReply that
// runs CONCURRENTLY with the forward() serving the operator's requested
// segment. On a cold mid-session seek the demuxer fetches target + successor;
// because these overlap, the successor hides in the target's shadow and our
// in-window first-touch seek costs ~285 ms (target cold serve ~204 ms + demuxer
// open/RTT ~80 ms) instead of the ~340 ms a serial target-then-successor would
// cost. A future refactor that makes segment fetches serial (a blocking
// forward, a single-flight queue over the shared NAM, dropping the async
// prefetch) would silently add ~55 ms per seek with no visible cause. Keep the
// fetches independent and concurrent.
void HlsProxy::prefetchAround(const QString &path)
{
    if (qEnvironmentVariableIsSet("WT_NO_PREFETCH")) return;   // leak bisect: isolate the read-ahead path
    const int slash = path.lastIndexOf(QLatin1Char('/'));
    if (slash < 0)
        return;
    const QString file = path.mid(slash + 1);          // "1235.ts"
    if (!file.endsWith(QLatin1String(".ts")))
        return;
    bool ok = false;
    const qlonglong n = file.left(file.size() - 3).toLongLong(&ok);   // strip ".ts"
    if (!ok || n < 0)
        return;
    const QString prefix = path.left(slash + 1);
    // SEQUENTIAL among themselves (still concurrent with the operator's own fetch of n):
    // n+1 first, n+2 only once n+1 has landed clean. The parallel form fetched n+2 while
    // n+1 was still rendering, and CV's renderer works out of order — so n+2 was served
    // with an UNKNOWABLE predecessor, header `X-Cilex-TS-Continuity: fallback`, and we
    // cached that joint for the session's lifetime: 2 corrupt frames, and under hardware
    // decode a VA-API failure and a heap abort (rock-n-roll soak 2026-09-12, n117 session
    // 89691a82: prefetch 2.ts and 3.ts → fallback at 04:13:10–11, our own prefetch of 1.ts
    // → 503 at 04:13:12). "The player does not fetch out of order" — this proxy did.
    for (int k = 1; k <= kReadAhead; ++k) {
        const QString next = prefix + QString::number(n + k) + QStringLiteral(".ts");
        if (m_segCache.contains(next))
            continue;
        if (m_inflight.contains(next))
            return;                                  // a chain is already running from here
        startPrefetch(next, kReadAhead - k);
        return;
    }
}

void HlsProxy::startPrefetch(const QString &path, int chain)
{
    m_inflight.insert(path);
    QNetworkRequest req{QUrl(m_upstream + path)};
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    if (s_upstreamTimeoutMs > 0) req.setTransferTimeout(s_upstreamTimeoutMs);
    QNetworkReply *reply = (m_prefetchNam ? m_prefetchNam : m_nam)->get(req);
    m_prefetchReplies.insert(path, reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply, path, chain]() {
        reply->deleteLater();
        m_inflight.remove(path);
        m_prefetchReplies.remove(path);
        // Best-effort: only cache a clean 200. A cold segment may 503 (still
        // rendering) — drop it; the real request will retry and warm the cache.
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray cc = reply->rawHeader("X-Cilex-TS-Continuity");
        // Logged like the player's own fetches: a prefetched segment is served later as
        // "cache=1" with no upstream line of its own, and the 2026-09-12 continuity case
        // (session 94e8d9c6, joint 2→3) could not be attributed because both segments
        // had arrived this way — order, code and the continuity header unrecorded.
        if (s_hlsLog)
            qInfo().noquote() << QStringLiteral("WTHLS prefetch code=%1 err=%2 bytes=%3 chain=%6 %4 cc=%5")
                                     .arg(code).arg(int(reply->error())).arg(reply->bytesAvailable())
                                     .arg(path.section(QLatin1Char('/'), -3))
                                     .arg(QString::fromLatin1(cc)).arg(chain);
        if (reply->error() != QNetworkReply::NoError)
            return;                                  // 503: not rendered yet — the chain stops here
        if (code != 200 && code != 0)
            return;
        if (cc == "fallback")
            return;                                  // never cache a fallback joint; a re-fetch self-heals (CV 2026-09-12 §1)
        cachePut(path, reply->readAll(), reply->header(QNetworkRequest::ContentTypeHeader).toByteArray());
        if (chain > 0)
            prefetchAround(path);                    // n+2 only now, behind a clean n+1
    });
}

// Serve the leader and everyone parked behind it, then forget the path. take()
// removes the entry as it reads it, so the bookkeeping cannot be left half-done and
// a second call for the same path is a harmless no-op.
bool HlsProxy::deliver(const QString &path, QPointer<QTcpSocket> leader, int code,
                       const QByteArray &contentType, const QByteArray &body)
{
    bool servedAny = false;
    if (leader && leader->state() == QAbstractSocket::ConnectedState) {
        writeResponse(leader, code, contentType, body);
        servedAny = true;
    }
    const QVector<QPointer<QTcpSocket>> parked = m_joiners.take(path);
    if (s_hlsLog && !parked.isEmpty())
        qInfo().noquote() << QStringLiteral("WTHLS served=%1 joiners %2")
                                 .arg(parked.size()).arg(path.section(QLatin1Char('/'), -1));
    for (const QPointer<QTcpSocket> &j : parked) {
        if (j && j->state() == QAbstractSocket::ConnectedState) {
            writeResponse(j, code, contentType, body);
            servedAny = true;
        }
    }
    return servedAny;
}

void HlsProxy::forward(QTcpSocket *sock, const QString &path, int attempt, int spentMs)
{
    // SINGLE-FLIGHT. Measured 2026-08-29 across 10/10 probe runs: the player requests
    // the SAME segment down two sockets, so we issued two concurrent upstream GETs and
    // pulled 7.57 MB to deliver a 3.79 MB segment — each copy then running at roughly
    // half the link (12.6-18 Mbit/s, against 32-36 whenever a segment happened to be
    // fetched only once). A later caller now parks on the leader's fetch.
    //
    // THE HAZARD, named because this file has already paid it once
    // (docs/perf/2026-07-10-windows-fsoak-proxy-wedge.md): a parked socket that never
    // receives a response wedges the demuxer permanently. So every terminal path in
    // the handler below routes through deliver() — including the one where the
    // LEADER's own socket died, where the parked sockets must still be answered. The
    // single path that deliberately does NOT release is the 503 retry, because there
    // the leader is still working on everyone's behalf.
    //
    // Only attempt 0 registers: a retry is the same leader continuing, not a new one.
    if (attempt == 0 && !s_noSingleFlight) {
        auto it = m_joiners.find(path);
        if (it != m_joiners.end()) {
            it->append(QPointer<QTcpSocket>(sock));
            if (s_hlsLog)
                qInfo().noquote() << QStringLiteral("WTHLS join=1 %1")
                                         .arg(path.section(QLatin1Char('/'), -1));
            return;
        }
        m_joiners.insert(path, {});          // we are the leader for this path
    }
    // CV's buffered-vs-chunked probe (see s_buffered). Segments only: playlists are
    // small and rewritten, so framing cannot matter there and adding the parameter
    // would only muddy the pairing.
    QString upath = path;
    if (s_buffered && isSegmentPath(path))
        upath += (path.contains(QLatin1Char('?')) ? QLatin1String("&buffered=1")
                                                  : QLatin1String("?buffered=1"));
    QNetworkRequest req{QUrl(m_upstream + upath)};
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    if (s_upstreamTimeoutMs > 0) req.setTransferTimeout(s_upstreamTimeoutMs);
    const QByteArray rid = nextRequestId();
    req.setRawHeader("X-Request-Id", rid);
    QNetworkReply *reply = m_nam->get(req);          // cookie auto-attached by shared jar
    QElapsedTimer fetchTimer;
    fetchTimer.start();
    // Split the fetch into WAITING vs READING. `ms` alone cannot distinguish "the
    // server had not answered yet" from "we were dragging the body across the
    // socket", and that is the whole question for the ~1 s per segment measured on
    // 2026-08-29 (CV serve 12-132 ms, plain urllib 678 ms for the same 3.79 MB).
    //   hdr = response headers arrived  -> upstream think time + first RTT
    //   fb  = first body byte read      -> transfer started
    //   ms  = finished                  -> ms-fb is the body read
    // QElapsedTimer is a value type carrying its start tick, so these copies all
    // measure from the same origin.
    // Guard the socket with QPointer: the player (GStreamer hlsdemux) aborts and
    // closes in-flight segment requests aggressively while scrubbing, which
    // deleteLater()s the socket. By the time this reply finishes — or the 503
    // retry timer fires 400ms later — sock may already be freed, so a raw
    // pointer here is a use-after-free. QPointer nulls out on destruction.
    // Declared HERE (not just before the finished handler) because the streaming
    // lambdas below write to it as chunks arrive.
    QPointer<QTcpSocket> guardedSock(sock);
    auto hdrMs = QSharedPointer<qint64>::create(-1);
    auto fbMs  = QSharedPointer<qint64>::create(-1);
    // STREAM SEGMENTS THROUGH INSTEAD OF BUFFERING THEM.
    //
    // Until 2026-08-30 this proxy was store-and-forward: it downloaded a whole
    // segment, then handed the complete body to the player. Measured on the booth,
    // CV's FIRST byte arrives at ~200 ms and the LAST at ~3,000 ms — so the player
    // was given nothing for ~2.8 s while the bytes it needed sat in our buffer, and
    // then decoded in 67 ms. That is the entire reason time-to-first-frame tracked
    // segment SIZE (0.27 MB -> 1.08 s, 20 MB -> 5.09 s) rather than link speed, and
    // why a phone on a slow line starts a video faster than this station did.
    //
    // `streaming` flips once headers are committed to the player's socket; from then
    // on chunks go straight through. `acc` keeps a copy, because the segment cache
    // still needs the whole body and a single-flight joiner cannot be handed bytes
    // that have already left the building — it gets the copy at the end.
    auto streaming = QSharedPointer<bool>::create(false);
    auto acc = QSharedPointer<QByteArray>::create();
    auto sent = QSharedPointer<qint64>::create(0);   // bytes handed to the player (truncation hook)
    // TS ALIGNMENT (2026-09-08 soak). Segments are MPEG-TS: 188-byte packets. When the upstream
    // died mid-body (503 budget spent, transfer timeout) the player was handed a body cut inside
    // a packet — FFmpeg "Stream ends prematurely"/"Packet corrupt" → VA-API surface sync failure →
    // heap corruption (three of the four baseline wall runs that got a session). The remainder
    // below the last whole packet is HELD here and only written on a clean finish, as CV sent it.
    const bool alignTs = isSegmentPath(path) && path.endsWith(QLatin1String(".ts"));
    auto tail = QSharedPointer<QByteArray>::create();
    auto chunked = QSharedPointer<bool>::create(false);   // body framing: chunked when no length is advertised
    // How long we spend INSIDE our own readyRead handler (append to acc + socket write),
    // summed over the fetch. Separates "the bytes were slow to arrive" from "we were
    // slow to move them": a 6.7 MB segment is appended to a growing QByteArray and
    // written to a loopback socket on this one thread, so our own cost is a real
    // candidate for the measured ~11-15 Mbit/s ceiling. Without this, that ceiling is
    // attributable to CV only by assumption -- and a letter has already been sent
    // saying so.
    auto work = QSharedPointer<qint64>::create(0);

    connect(reply, &QNetworkReply::metaDataChanged, reply,
            [this, reply, guardedSock, path, fetchTimer, hdrMs, streaming, chunked]() {
        if (*hdrMs < 0) *hdrMs = fetchTimer.elapsed();
        if (*streaming || s_noStream)
            return;
        // Playlists are REWRITTEN (rewritePlaylist: EXT-X-GAP removal, discontinuity
        // normalisation), so they cannot be answered until complete.
        if (!isSegmentPath(path))
            return;
        if (s_slowMs > 0)
            return;                       // the slow-backend test hook needs buffering
        // Commit only on a definite 200: a 503 must stay on the retry path and a
        // transport error must still be able to become a 502. Neither is possible
        // once we have put headers on the wire.
        if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200)
            return;
        if (!guardedSock || guardedSock->state() != QAbstractSocket::ConnectedState)
            return;
        QByteArray ct = reply->header(QNetworkRequest::ContentTypeHeader).toByteArray();
        if (ct.isEmpty()) ct = QByteArrayLiteral("video/mp2t");
        const QVariant clen = reply->header(QNetworkRequest::ContentLengthHeader);
        qint64 advertise = clen.isValid() ? clen.toLongLong() : -1;
        // Measurement hook (see s_firstSegBytes): advertise the truncated length so the
        // player treats the short body as a COMPLETE segment, which is what it would
        // receive if CV emitted a shorter one.
        if (s_firstSegBytes > 0 && (advertise < 0 || advertise > s_firstSegBytes))
            advertise = s_firstSegBytes;
        writeHead(guardedSock, 200, ct, advertise);
        *chunked = (advertise < 0);
        *streaming = true;
    });

    connect(reply, &QNetworkReply::readyRead, reply,
            [reply, guardedSock, fetchTimer, fbMs, streaming, acc, sent, work, tail, alignTs, chunked]() {
        QElapsedTimer wt; wt.start();
        const auto addWork = qScopeGuard([&wt, work]() { *work += wt.nsecsElapsed() / 1000; });
        if (*fbMs < 0) *fbMs = fetchTimer.elapsed();
        if (!*streaming)
            return;                       // buffered path still reads it all in finished
        const QByteArray chunk = reply->readAll();
        if (chunk.isEmpty())
            return;
        acc->append(chunk);               // keep a copy for the cache and joiners
        if (!guardedSock || guardedSock->state() != QAbstractSocket::ConnectedState)
            return;
        // Measurement hook: stop at the advertised truncated length. `acc` still gets
        // the whole body, so the cache and any joiners stay correct and honest — only
        // the bytes handed to THIS player are cut.
        if (s_firstSegBytes > 0) {
            const qint64 room = qint64(s_firstSegBytes) - *sent;
            if (room <= 0)
                return;
            const QByteArray cut = chunk.left(int(qMin<qint64>(room, chunk.size())));
            writeBody(guardedSock, cut, *chunked);
            *sent += cut.size();
            if (*sent >= s_firstSegBytes) {
                guardedSock->flush();     // player has a complete segment: let it decode NOW
                // AND STOP PULLING FROM CV. Truncating only what the player sees, while
                // still dragging the whole 7.4 MB down the wire, changes nothing: the
                // link is the bottleneck, so the next segment queues behind the tail we
                // no longer want. (Measured 2026-08-31: client-side-only truncation gave
                // 7.7-27.9 s, indistinguishable from the 5.1-11.4 s control.) A genuinely
                // shorter segment costs less BANDWIDTH, which is the whole point.
                QMetaObject::invokeMethod(reply, "abort", Qt::QueuedConnection);
            }
            return;
        }
        if (alignTs) {                    // whole packets only; the rest waits for the next chunk
            tail->append(chunk);
            const int whole = (tail->size() / 188) * 188;
            if (whole > 0) {
                writeBody(guardedSock, tail->left(whole), *chunked);
                tail->remove(0, whole);
            }
            return;
        }
        writeBody(guardedSock, chunk, *chunked);   // ...and give it to the player NOW
    });
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, guardedSock, path, attempt, spentMs, fetchTimer, rid, hdrMs, fbMs,
             streaming, acc, work, tail, alignTs, chunked]() {
        reply->deleteLater();
        // A `fallback` joint is served (the player asked for these bytes) but never cached:
        // the next fetch of the same index self-heals to `shifted` once its predecessor has
        // been counted (CV 2026-09-12 §1), and a cached copy would pin 2 corrupt frames —
        // and under hardware decode a heap abort — for the session's lifetime.
        const bool ccFallback = reply->rawHeader("X-Cilex-TS-Continuity") == "fallback";
        if (s_hlsLog) {
            const int logCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            // Server-Timing carries CV's OWN decomposition — serve, queue, index,
            // storage, serialize, frags, storageops, and cache;desc="hit|miss" — and
            // has shipped on EVERY response since 2026-07-11 (CV letter 2026-08-29 §3).
            // We were throwing it away for seven weeks and then asked them to build it.
            // With it: our ms= minus their serve= is transport, and their own terms name
            // which server phase was slow — no extra server-side logging required.
            const QByteArray st = reply->rawHeader("Server-Timing");
            // X-Cilex-Mosaic-State names WHICH 503 this is — rendering (work already
            // running) vs saturated (queue full). Appended only when present, so
            // single-camera lines stay clean; without it our own logs cannot tell the
            // two apart, which is how 549 saturated responses went unnoticed here.
            const QByteArray mst = reply->rawHeader("X-Cilex-Mosaic-State");
            // X-Cilex-TS-Continuity says how CV joined this segment's continuity counters
            // to its predecessor's: first | shifted | fallback. `fallback` is the corrupt
            // last-two-frames case (CV letters 2026-09-11/12); logging it per segment, in
            // the player's own fetch order, is the evidence CV asked for (session id + index).
            const QByteArray cc = reply->rawHeader("X-Cilex-TS-Continuity");
            // bytesAvailable() does NOT consume the buffer — readAll() below still gets
            // the whole body. Logging the size matters: a "383,896 bytes" figure carried
            // over from a DIFFERENT session sent one analysis down the wrong road, when
            // the segment actually measured here is 3.79 MB. Never infer a size again.
            // On the STREAMED path readyRead has already drained the reply into `acc`,
            // so bytesAvailable() is only the tail — reporting it alone printed
            // bytes=0 for every segment, which would have re-created exactly the
            // size-blindness this field was added to prevent.
            const qint64 nbytes = *streaming ? (acc->size() + reply->bytesAvailable())
                                             : reply->bytesAvailable();
            // work= is OUR own microseconds inside readyRead (append + socket write),
            // summed. ms - work is time we spent waiting rather than moving bytes.
            // stream=1 means we committed headers to the player and fed it bytes as
            // they arrived; stream=0 means this request fell to the BUFFERED path and
            // the player got nothing until the whole fragment had landed.
            //
            // WHY THIS FIELD EXISTS (2026-09-01, 40 powered launches): the first open
            // is bimodal — 8/20 at 672-1,368 ms and 12/20 at 4,374-8,806 ms with an
            // empty gap — on IDENTICAL inputs. Same camera, day, build, config, target
            // instant. That rules out every parameter (aim, fragment, size, keyframe,
            // concurrency) and leaves a race. In the fast mode NO fetch completes
            // before first_frame; in the slow mode first frame lands ~150 ms after a
            // 6-7 MB fetch finishes — which is exactly what the buffered path looks
            // like. Streaming is committed only if, at metaDataChanged, the status is
            // 200 AND the player's socket is still connected (see :477-480); nothing
            // recorded whether that check passed. Now it does.
            QString line = QStringLiteral("WTHLS a=%1 code=%2 ms=%3 hdr=%4 fb=%5 work=%6 bytes=%7 stream=%9 rid=%8 ")
                .arg(attempt).arg(logCode).arg(fetchTimer.elapsed())
                .arg(*hdrMs).arg(*fbMs).arg(*work / 1000).arg(nbytes)
                .arg(QString::fromLatin1(rid))
                .arg(*streaming ? 1 : 0);
            line += path.section(QLatin1Char('/'), -3);
            line += QStringLiteral(" st=[") + QString::fromUtf8(st) + QLatin1Char(']');
            if (!mst.isEmpty())
                line += QStringLiteral(" mstate=") + QString::fromLatin1(mst);
            if (!cc.isEmpty())
                line += QStringLiteral(" cc=") + QString::fromLatin1(cc);
            qInfo().noquote() << line;
        }
        // STREAMED: the leader already has its bytes, so this is only the tail, the
        // cache, and the joiners. Nothing below applies — the 503 retry and the 502
        // path are both unreachable once a 200 has been committed to the wire.
        if (*streaming) {
            const QByteArray last = reply->readAll();   // whatever arrived after the last readyRead
            acc->append(last);
            QByteArray ct = reply->header(QNetworkRequest::ContentTypeHeader).toByteArray();
            if (ct.isEmpty()) ct = QByteArrayLiteral("video/mp2t");
            const bool leaderWasUp = guardedSock && guardedSock->state() == QAbstractSocket::ConnectedState;
            if (leaderWasUp) {
                // A clean finish hands over the held remainder (and any final bytes) exactly as
                // CV sent them; a mid-body failure drops them — never a cut packet on the wire.
                if (reply->error() == QNetworkReply::NoError) {
                    if (alignTs) { tail->append(last); if (!tail->isEmpty()) writeBody(guardedSock, *tail, *chunked); }
                    else if (!last.isEmpty()) writeBody(guardedSock, last, *chunked);
                    if (*chunked)
                        guardedSock->write("0\r\n\r\n");   // the terminator: FFmpeg sees EOF, not EIO
                }
                tail->clear();
                guardedSock->flush();
                guardedSock->disconnectFromHost();   // Connection: close terminates the body
            }
            if (reply->error() == QNetworkReply::NoError) {
                if (!ccFallback) cachePut(path, *acc, ct);
                deliver(path, nullptr, 200, ct, *acc);   // nullptr = leader already served
                noteDeliveryOutcome(path, 200, {}, true);
            } else {
                // Upstream died mid-body. The leader gets a short read and its own
                // retry loop handles that; joiners must NOT be handed the truncated
                // copy, so they get a 502 and re-ask instead.
                const QByteArray errBody = QByteArrayLiteral("upstream failed mid-stream");
                const bool joinerServed = deliver(path, nullptr, 502, QByteArrayLiteral("text/plain"), errBody);
                noteDeliveryOutcome(path, 502, errBody, leaderWasUp || joinerServed);
            }
            return;
        }
        // Deliberately NO early return when the leader's socket has gone. Sockets may
        // be parked behind this fetch and still need an answer — deliver() copes with
        // a dead leader. Reading the body regardless also warms the cache for a
        // re-seek even when the original requester walked away, which the old
        // early-return threw away.
        const int code = reply->attribute(
            QNetworkRequest::HttpStatusCodeAttribute).toInt();
        // Cold fragment remux / cold mosaic render. A cold 16-cell mosaic takes the
        // backend ~25-45s to produce the landed-on segment (measured 2026-06-11,
        // ~0.36× realtime render) — far beyond any per-request budget we can hold:
        // GStreamer's souphttpsrc aborts its HTTP request at ~15s, so the chain
        // must answer BEFORE that. 12 retries ≈ 13s at Retry-After:1 stays just
        // under it; the player then gets a clean 503 and its outer fragment-retry
        // loop (patient, playlist refetch + re-request) paces the long render.
        // Holding longer was measured WORSE (souphttpsrc timeout + socket churn).
        // TWO 503 STATES, and until 2026-08-29 we only ever handled one. The comment
        // above names `rendering` because that is the only value we anticipated;
        // CV's X-Cilex-Mosaic-State actually carries two (their letter, reply2 §3):
        //   rendering  — a cold composite is BUILDING       Retry-After 1
        //   saturated  — the render backlog is AT ITS CAP   Retry-After 3
        // Retrying `rendering` waits on work already running. Retrying `saturated`
        // re-queues against a queue that is FULL — and the old
        // `qBound(400, ra * 1000, 2000)` silently clamped their 3 s down to 2 s, so
        // we re-asked FASTER than we were told to, exactly when the renderer had no
        // room. 136 soak cycles produced 6,924 responses (~51/cycle), 549+ saturated.
        //
        // Worse, the ceiling could not express the invariant it stood in for: at
        // 12 x 2000 ms the chain ran 24 s and blew straight through souphttpsrc's
        // ~15 s abort, earning a player re-request on top of our own retries. So
        // honour Retry-After up to 8 s and bound the TOTAL instead. At Retry-After:1
        // that is 12 retries ≈ 13 s — today's behaviour, unchanged. At Retry-After:3
        // it is ~4 retries ≈ 12 s, three times fewer arrivals and inside the abort.
        if (code == 503 && attempt < 12) {
            int delayMs = m_minRetryDelayMs;         // single-camera remux is sub-second
            bool ok = false;
            const int ra = reply->rawHeader("Retry-After").toInt(&ok);
            if (ok && ra > 0) delayMs = qBound(m_minRetryDelayMs, ra * 1000, m_maxRetryDelayMs);
            if (spentMs + delayMs <= m_retryBudgetMs) {
                QTimer::singleShot(delayMs, this,
                                   [this, guardedSock, path, attempt, spentMs, delayMs]() {
                    if (guardedSock && guardedSock->state() == QAbstractSocket::ConnectedState) {
                        forward(guardedSock, path, attempt + 1, spentMs + delayMs);
                    } else {
                        // Leader abandoned mid-retry. Anyone parked behind it would
                        // otherwise wait forever — this is the wedge. A clean 503 hands
                        // them to the player's own patient re-ask loop.
                        deliver(path, nullptr, 503, QByteArrayLiteral("text/plain"),
                                QByteArrayLiteral("upstream retry abandoned"));
                    }
                });
                return;
            }
            // Budget spent: fall through and hand the player a CLEAN 503 so its own
            // patient outer loop (playlist refetch + re-request) paces the render —
            // which is what the block above always intended to happen at attempt 12.
        }
        // Build the response ONCE, then hand it to exactly one delivery point below.
        int outCode = 200;
        QByteArray outCt, body;
        if (reply->error() != QNetworkReply::NoError && code == 0) {
            outCode = 502;
            outCt = QByteArrayLiteral("text/plain");
            body = reply->errorString().toUtf8();
        } else {
            body = reply->readAll();
            outCt = reply->header(QNetworkRequest::ContentTypeHeader).toByteArray();
            if ((code == 200 || code == 0) && (path.endsWith(QLatin1String(".m3u8")) || outCt.contains("mpegurl"))) {
                body = rewritePlaylist(body);
                recordPlaylistSegCount(path, body);
                if (outCt.isEmpty()) outCt = QByteArrayLiteral("application/vnd.apple.mpegurl");
            } else if (isSegmentPath(path) && (code == 200 || code == 0) && !ccFallback) {
                cachePut(path, body, outCt);   // warm the cache for re-seeks to this region
            }
            outCode = code ? code : 200;
            if (outCt.isEmpty()) outCt = QByteArrayLiteral("application/octet-stream");
        }
        // TEST hook: hold a segment response s_slowMs before delivering, to emulate a
        // slow backend so the player's read blocks (as it does on a degraded backend).
        // Deferred on THIS (proxy) thread; the socket may be closed meanwhile (player
        // teardown / disconnect) → writeResponse no-ops on a non-connected socket.
        if (s_slowMs > 0 && isSegmentPath(path)) {
            static int s_nthSeg = 0;   // WT_HLS_SLOW_EVERY: hold only every Nth segment
            if (++s_nthSeg % s_slowEvery == 0) {
                QTimer::singleShot(s_slowMs, this,
                                   [this, path, guardedSock, outCode, outCt, body]() {
                    const bool served = deliver(path, guardedSock, outCode, outCt, body);   // still the one exit
                    noteDeliveryOutcome(path, outCode, body, served);
                });
                return;
            }
        }
        const bool served = deliver(path, guardedSock, outCode, outCt, body);
        noteDeliveryOutcome(path, outCode, body, served);
    });
}

// /api/review -> /review, drop #EXT-X-GAP placeholder segments, and normalize
// #EXT-X-DISCONTINUITY so EVERY media segment is preceded by exactly one.
//
// Why (diagnosed 2026-06-14): every review/mosaic segment is encoded
// independently and RESETS its PTS (single-cam segments start at ~1.4 s, mosaic
// at 0). hlsdemux2 only stays in sync across a PTS reset if a #EXT-X-DISCONTINUITY
// announces it. Continuous 24/7 cameras get one per segment from the backend and
// play fine; motion-triggered clips (and cold mosaics) DON'T get them between
// in-clip segments, so the player decodes the first segment then freezes on the
// backward PTS jump while the playhead clock free-runs — frozen frame, ticking
// timer (reproduced on .106's motion clips: stalled after ~5 s of each clip).
// We add the missing tags, deduped, so it's a no-op where the backend already
// emits them (.108, mosaic post-0d71c0d). Backend letter filed; this is the
// client safety net. Also strips #EXT-X-GAP dead-air so playback skips gaps.
QByteArray HlsProxy::rewritePlaylist(const QByteArray &in)
{
    QByteArray s = in;
    s.replace("/api/review/", "/review/");
    const QList<QByteArray> lines = s.split('\n');

    // Pass 1 — strip #EXT-X-GAP blocks: remove the gap's #EXTINF (+ a preceding
    // #EXT-X-PROGRAM-DATE-TIME) and the gap-N.ts URI, so playback skips dead air.
    QList<QByteArray> kept;
    kept.reserve(lines.size());
    bool skipNextSeg = false;
    for (const QByteArray &line : lines) {
        const QByteArray t = line.trimmed();
        if (skipNextSeg && t.endsWith(".ts")) { skipNextSeg = false; continue; }
        if (t == "#EXT-X-GAP") {
            while (!kept.isEmpty()) {
                const QByteArray lt = kept.last().trimmed();
                if (lt.startsWith("#EXTINF") || lt.startsWith("#EXT-X-PROGRAM-DATE-TIME"))
                    kept.removeLast();
                else break;
            }
            skipNextSeg = true;
            continue;
        }
        kept.append(line);
    }

    // macOS diet (2026-08-17): trust the UPSTREAM discontinuity structure — dedupe and
    // drop leading tags, but never inject. The injector below marks EVERY segment
    // boundary as a discontinuity (the legacy-session crutch); FFmpeg tolerates that,
    // but if the darwin/AVFoundation backend is serving MediaPlayer, AVPlayer restarts
    // its pipeline at each marked break and freezes after the first segment — the
    // operator's v1.1.101 symptom (first frame renders, then a still). Measured upstream
    // tonight: a continuous session's playlist carries NO mid-window discontinuities;
    // the injected ones were pure fabrication for this player.
    //
    // RUNTIME-SELECTABLE SINCE 2026-09-01, because "FFmpeg tolerates it" was never
    // measured — only observed not to break. Counted on the booth from one playback
    // session's demuxer log: 1,488 `Skip ('#EXT-X-DISCONTINUITY')` against 1,502
    // `Skip ('#EXT-X-PROGRAM-DATE-TIME')`, a 0.99:1 ratio — i.e. essentially every
    // segment handed to hlsdemux is flagged as a timeline break, on a session whose
    // upstream carries none. Whether that costs startup time is the open question;
    // WT_HLS_TRUST_DISC=1 is the A/B lever. DEFAULT IS UNCHANGED on Windows/Linux:
    // macOS keeps trusting upstream, everyone else keeps injecting until measured.
    static const bool trustUpstreamDisc =
#ifdef Q_OS_MACOS
        true;
#else
        qEnvironmentVariableIsSet("WT_HLS_TRUST_DISC");
#endif
    if (trustUpstreamDisc) {
        QList<QByteArray> mout;
        mout.reserve(kept.size());
        bool sawSeg = false, pendingDisc = false;
        for (const QByteArray &line : kept) {
            const QByteArray t = line.trimmed();
            if (t == "#EXT-X-DISCONTINUITY") { pendingDisc = sawSeg; continue; }   // hold one; drop leading
            if (pendingDisc && (t.startsWith("#EXTINF") || t.startsWith("#EXT-X-PROGRAM-DATE-TIME"))) {
                mout.append(QByteArrayLiteral("#EXT-X-DISCONTINUITY"));
                pendingDisc = false;
            }
            mout.append(line);
            if (t.endsWith(".ts")) sawSeg = true;
        }
        return mout.join('\n');
    }

    // Pass 2 — ensure each real segment is preceded by exactly one discontinuity
    // (inject before its metadata block; dedupe consecutive; drop leading ones —
    // the first segment establishes the timeline and needs none).
    QList<QByteArray> out;
    out.reserve(kept.size() + 16);
    bool needDiscont = false;     // a segment was emitted; the next one needs a discontinuity
    for (const QByteArray &line : kept) {
        const QByteArray t = line.trimmed();
        if (t == "#EXT-X-DISCONTINUITY") {
            if (!needDiscont) continue;            // dedupe / drop leading
            needDiscont = false;
            out.append(line);
            continue;
        }
        if (needDiscont && (t.startsWith("#EXT-X-PROGRAM-DATE-TIME") || t.startsWith("#EXTINF"))) {
            out.append(QByteArrayLiteral("#EXT-X-DISCONTINUITY"));
            needDiscont = false;
        }
        out.append(line);
        if (t.endsWith(".ts")) needDiscont = true;   // the NEXT segment needs one
    }
    return out.join('\n');
}

void HlsProxy::forwardLive(QTcpSocket *sock, const QString &upath)
{
    // Round-robin over the live pool (see the header). History: a single shared
    // manager capped a remote wall at 6 tiles when the rung was one endless fMP4
    // GET per tile (measured 2026-09-10); with HLS every request is short, so a
    // small keep-alive pool is both faster and kinder to CV than a manager per
    // request would be.
    QNetworkAccessManager *nam = m_livePool.isEmpty() ? m_nam
                                                       : m_livePool.at((m_liveRr++) % m_livePool.size());
    QNetworkRequest req{QUrl(m_upstream + upath)};
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setRawHeader("X-Request-Id", nextRequestId());
    QNetworkReply *reply = nam->get(req);
    QPointer<QTcpSocket> guarded(sock);
    auto headered = QSharedPointer<bool>::create(false);
    connect(reply, &QNetworkReply::metaDataChanged, reply, [this, reply, guarded, headered]() {
        if (*headered)
            return;
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (code <= 0)
            return;
        *headered = true;
        if (!guarded) { reply->abort(); return; }
        const QByteArray ct = reply->header(QNetworkRequest::ContentTypeHeader).toByteArray();
        writeHead(guarded, code, ct.isEmpty() ? QByteArrayLiteral("application/octet-stream") : ct, -1);
        if (guarded->property("head").toBool()) {   // HEAD probe: headers only, then done
            guarded->disconnectFromHost();
            reply->abort();
        }
    });
    connect(reply, &QNetworkReply::readyRead, reply, [reply, guarded, headered]() {
        if (!guarded) { reply->abort(); return; }
        // Loopback player slower than the stream for this long = it is gone in
        // all but name; cap the kernel-buffer pileup instead of growing forever.
        if (guarded->bytesToWrite() > 8 * 1024 * 1024) { reply->abort(); return; }
        // CHUNK-FRAMED, because writeHead() declares Transfer-Encoding: chunked for
        // every length-less body (f648146). Writing the bytes raw under that header
        // is a malformed response: AVFoundation answers "Failed to load media" and
        // every remote tile dies. Measured on the operator's colleague 2026-09-18,
        // 524 failures in one session; curl calls it "chunk hex-length char not a
        // hex digit: 0x23" — 0x23 being the '#' of #EXTM3U.
        writeBody(guarded, reply->readAll(), *headered);
    });
    connect(reply, &QNetworkReply::finished, reply, [this, reply, guarded, headered]() {
        reply->deleteLater();
        if (!guarded)
            return;
        if (!*headered) {          // upstream failed before headers: say so honestly
            writeResponse(guarded, 502, "text/plain", "upstream failed");
            return;
        }
        guarded->write("0\r\n\r\n");   // terminate the chunked body: EOF, not a truncated stream
        guarded->disconnectFromHost();
    });
    // The player hanging up (teardown, a ladder move) must stop the upstream pull.
    connect(sock, &QTcpSocket::disconnected, reply, &QNetworkReply::abort);
}

// Body writer for the streaming path (2026-09-11). A body sent with NO length and ended by a socket
// close makes FFmpeg's HTTP reader return EIO instead of EOF at the end of EVERY segment —
// "Stream ends prematurely at N, should be 18446744073709551615" then "Error during demuxing:
// Input/output error" (reproduced standalone against one of CV's clean 72-frame segments; a
// Content-Length or proper chunked framing decodes silently). The mpegts demuxer then flags the
// segment's last two frames corrupt (dts 525000/532500 of a 6 s, 12 fps mosaic segment), and the
// VA-API decoder died on those slices in 6 of 7 wall runs on 2026-09-08. So: no length known →
// chunked framing, with the terminator on a clean finish only; a mid-body upstream failure closes
// without it, which is the one case where "premature" is the truth.
static void writeBody(QTcpSocket *sock, const QByteArray &bytes, bool chunked)
{
    if (!sock || bytes.isEmpty() || sock->state() != QAbstractSocket::ConnectedState)
        return;
    if (chunked) {
        sock->write(QByteArray::number(bytes.size(), 16) + "\r\n");
        sock->write(bytes);
        sock->write("\r\n");
    } else {
        sock->write(bytes);
    }
}

void HlsProxy::cancelPrefetches()
{
    if (m_prefetchReplies.isEmpty())
        return;
    const int n = m_prefetchReplies.size();
    const auto replies = m_prefetchReplies;      // abort() re-enters finished → mutates the hash
    for (auto it = replies.constBegin(); it != replies.constEnd(); ++it)
        if (it.value()) it.value()->abort();
    m_prefetchReplies.clear();
    m_inflight.clear();
    if (s_hlsLog)
        qInfo().noquote() << QStringLiteral("WTHLS prefetch-cancel n=%1 (session abandoned)").arg(n);
}

void HlsProxy::prewarmPlaylist(const QString &path)
{
    if (path.isEmpty() || !m_nam)
        return;
    QNetworkRequest req{QUrl(m_upstream + path)};
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    if (s_upstreamTimeoutMs > 0) req.setTransferTimeout(s_upstreamTimeoutMs);
    QElapsedTimer t; t.start();
    QNetworkReply *reply = m_nam->get(req);      // DEMAND pool: this is the player's fetch, just early
    connect(reply, &QNetworkReply::finished, this, [this, reply, path, t]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError)
            return;                              // the player's own request will do it properly
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (code != 200 && code != 0)
            return;
        PlEntry e;
        e.ct = reply->header(QNetworkRequest::ContentTypeHeader).toByteArray();
        if (e.ct.isEmpty()) e.ct = QByteArrayLiteral("application/vnd.apple.mpegurl");
        e.body = rewritePlaylist(reply->readAll());   // exactly what forward() would have sent
        recordPlaylistSegCount(path, e.body);
        e.atMs = QDateTime::currentMSecsSinceEpoch();
        m_plCache.insert(path, e);
        if (s_hlsLog)
            qInfo().noquote() << QStringLiteral("WTHLS prewarm ms=%1 bytes=%2 %3")
                                     .arg(t.elapsed()).arg(e.body.size())
                                     .arg(path.section(QLatin1Char('/'), -2));
    });
}

void HlsProxy::writeHead(QTcpSocket *sock, int code, const QByteArray &contentType, qint64 len)
{
    if (!sock || sock->state() != QAbstractSocket::ConnectedState)
        return;
    QByteArray resp = "HTTP/1.1 " + QByteArray::number(code) + ' ' + httpReasonPhrase(code) + "\r\n";
    resp += "Content-Type: " + contentType + "\r\n";
    if (len >= 0)
        resp += "Content-Length: " + QByteArray::number(len) + "\r\n";
    else
        resp += "Transfer-Encoding: chunked\r\n";   // see writeBody: never a length-less close-delimited body
    resp += "Cache-Control: no-store\r\n";
    resp += "Connection: close\r\n\r\n";
    sock->write(resp);
    sock->flush();
}

void HlsProxy::writeResponse(QTcpSocket *sock, int code, const QByteArray &contentType,
                             const QByteArray &body)
{
    if (sock->state() != QAbstractSocket::ConnectedState)
        return;
    QByteArray resp = "HTTP/1.1 " + QByteArray::number(code) + ' ' + httpReasonPhrase(code) + "\r\n";
    resp += "Content-Type: " + contentType + "\r\n";
    resp += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    resp += "Cache-Control: no-store\r\n";
    resp += "Connection: close\r\n\r\n";
    resp += body;
    sock->write(resp);
    sock->flush();
    sock->disconnectFromHost();
}
