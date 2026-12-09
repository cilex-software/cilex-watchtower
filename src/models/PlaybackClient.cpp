#include "PlaybackClient.h"
#include "WireTime.h"
#include "ServerMessage.h"
#include "ServerCodes.h"
#include "StationNam.h"

#include <QMutex>
#include <QColor>
#include <QImage>
#include "HlsProxy.h"
#include <QThread>
#include "AuthController.h"
#include "ClipTranscoder.h"

#include <QNetworkAccessManager>
#include <QNetworkCookie>
#include <QNetworkCookieJar>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QTimer>
#include <QFileInfo>
#include <QPointer>
#include <QUrl>
#include <QUrlQuery>
#include <QFile>
#include <QDateTime>
#include <QSettings>
#include <QTimeZone>

// The operator's IANA timezone (e.g. "Europe/Moscow"). The coverage calendar
// buckets footage days with date(start_time AT TIME ZONE tz) on the backend, so
// we must send the operator's local tz or day-dots bucket in UTC and land on the
// wrong calendar day near midnight (pilot is UTC+3 — a 3h skew). Everything else
// in the UI already renders in system-local time, so the system tz is the
// operator's tz; fall back to UTC if the zone has no IANA id.
static QString operatorTz()
{
    const QByteArray id = QTimeZone::systemTimeZone().id();
    return id.isEmpty() ? QStringLiteral("UTC") : QString::fromUtf8(id);
}

// Running requests a NAM currently has open to `host` — how full its 6-connection
// per-host pool is when we dispatch a session POST ([PBTIME] diagnostics).
static int runningTo(QNetworkAccessManager *nam, const QString &host)
{
    int n = 0;
    const auto replies = nam->findChildren<QNetworkReply *>();
    for (auto *r : replies)
        if (r->isRunning() && r->url().host() == host)
            ++n;
    return n;
}

namespace {
// Control-call transfer budget (ms) for the two calls a stalled backend leaves the
// operator staring at: the session POST and the coverage GET.
//
// Qt's setTransferTimeout is an IDLE timeout, not a deadline - it resets on every
// byte, so a slow-but-progressing transfer is never aborted (the note at
// HlsProxy.cpp:115 spells this out). Both of these return small JSON in one burst,
// so in practice the window IS the queue wait, which is exactly what needs bounding:
// on 2026-09-22 CV's API stalled ~111 s (both /events polls returned in the same
// millisecond, while RTSP on :8554 kept flowing) and the session POST simply hung.
// The screen read "Loading recording..." for 110 s with no error, because
// PlaybackClient was the one client here that set no timeout at all - AuthController,
// WatchClient and HlsProxy all do.
//
// SIZED OFF MEASUREMENTS, NOT FEEL, because too tight is actively harmful. A timeout
// surfaces as code 0, which requestSession() already retries twice at 500 ms, and
// EVERY attempt calls cancelPrefetches() - so a budget under the real worst case
// would tear the read-ahead down three times per jump and re-create the abandoned-
// session waste that the 2026-09-22 read-ahead fix removed. The numbers it must
// clear: coverage 9,847 ms under the startup burst (against 1,030 ms idle - see
// fetchCoverage), worst full jump 8,233 ms on the fixed build, and the proxy's own
// upstream bound of 10,000 ms. 30 s is ~3x the worst of those, costs nothing on a
// healthy path (Qt arms a timer that never fires), and still turns a two-minute hang
// into a stated fault in a quarter of the time.
// ANNOUNCING AND GIVING UP ARE TWO DIFFERENT DEADLINES, and conflating them is what
// made the first cut of this wrong. The operator's complaint was SILENCE, not the
// waiting - so say "not responding" early, while the one request keeps waiting.
//
// Why one request and not a ladder: CV read their own source on 2026-09-22 and found
// /events calls pool.acquire() with NO timeout against max_size=10 (asyncpg waits
// indefinitely), wrapped around two 30 s-bounded commands - so a request can sit in an
// uncounted queue for as long as it likes. Against a queue, three retries do not buy
// three chances, they buy three POSITIONS IN THE SAME QUEUE; and since each abandoned
// POST may still have created a review session, the ladder also tripled a WRITE
// against a backend already struggling. (Argument from CV via the Linux dev box.)
//
// So: ONE request, the same total patience the 3x30 s ladder had, and the banner 70 s
// earlier than that ladder managed. Announce at 2x the worst measured healthy control
// call (coverage 9,847 ms under the startup burst); give up at 90 s, which also clears
// the worst full jump on the fixed build (8,233 ms) and the proxy's own 10 s upstream
// bound. Neither fires on a healthy path: Qt just arms timers that never go off.
const int s_apiDeadlineMs = []{
    const int v = qEnvironmentVariableIntValue("WT_PB_API_TIMEOUT_MS");
    return v != 0 ? v : 90000;
}();
const int s_apiAnnounceMs = []{
    const int v = qEnvironmentVariableIntValue("WT_PB_API_ANNOUNCE_MS");
    if (v != 0) return v;
    return qMin(20000, s_apiDeadlineMs / 2);      // never announce after we have given up
}();
}

PlaybackClient::PlaybackClient(QObject *parent)
    : QObject(parent)
{
    auto *auth = AuthController::instance();
    // OWN QNetworkAccessManager — not the shared AuthController one. QNAM opens at
    // most 6 concurrent connections per host, and the shared NAM also carries the
    // event-thumbnail (CvImageProvider) + events/health traffic to the same backend;
    // a calendar day-open's session POST queued behind that storm for SECONDS
    // (measured 2026-07-02: inflight=12 → 2.3 s, inflight=6 → 0.5 s, inflight=0 →
    // 0.17 s, while the same POST via curl was always ~0.25 s — the "historic
    // playback is awfully slow" report). A private pool makes playback control calls
    // (sessions/coverage/timeline/exports) independent of thumbnail storms. The auth
    // cookie is mirrored from AuthController (same pattern as HlsProxy::setAuthToken).
    m_nam = new StationNam(this);
    m_baseUrl = auth->baseUrl();
    applyAuthCookie();

    // Ask the local ffmpeg what it can do, once, off the GUI thread. The drawer offers
    // overlay burn-in and a compression ladder that a slim ffmpeg cannot deliver; see
    // ClipTranscoder::probeCapabilities for why this is per-machine on macOS.
    ClipTranscoder::probeCapabilities(this, [this](bool haveFfmpeg, bool haveDrawtext) {
        // Overlays need an ENCODER, not drawtext: without drawtext the text is drawn
        // in Qt and composited with the core `overlay` filter. So the checkboxes are
        // withheld only when there is no usable ffmpeg at all.
        const bool overlays = haveFfmpeg && ClipTranscoder::caps().any();
        Q_UNUSED(haveDrawtext)
        if (m_transcodeSupported == haveFfmpeg && m_overlaysSupported == overlays)
            return;
        m_transcodeSupported = haveFfmpeg;
        m_overlaysSupported = overlays;
        qInfo("[FFMPEG] ffmpeg=%s -> overlays %s, local re-encode %s",
              haveFfmpeg ? "yes" : "NOT FOUND",
              overlays ? "offered" : "WITHHELD", haveFfmpeg ? "offered" : "WITHHELD");
        emit exportCapsChanged();
    });

    // The HLS proxy runs on its OWN thread so it keeps serving the player's segment reads even while the GUI
    // thread is blocked — e.g. inside QMediaPlayer teardown on the wall↔Live transition, where a GUI-thread
    // proxy deadlocked (stop() waits for the demuxer, the demuxer waits for a segment, the proxy can't serve
    // it). It has its own NAM, so we hand it the upstream URL + the session token over queued calls.
    m_proxyThread = new QThread(this);
    m_proxyThread->setObjectName(QStringLiteral("hls-proxy"));
    m_proxy = new HlsProxy;                   // no parent — lives on m_proxyThread
    m_proxy->moveToThread(m_proxyThread);
    connect(m_proxyThread, &QThread::finished, m_proxy, &QObject::deleteLater);
    m_proxyThread->start();
    QMetaObject::invokeMethod(m_proxy, "init", Qt::BlockingQueuedConnection);   // NAM + listen, on the proxy thread
    QMetaObject::invokeMethod(m_proxy, "setUpstream", Qt::QueuedConnection, Q_ARG(QString, m_baseUrl));
    QMetaObject::invokeMethod(m_proxy, "setAuthToken", Qt::QueuedConnection, Q_ARG(QString, auth->token()));
    connect(m_proxy, &HlsProxy::playbackDeliveryFailed, this,
            [this](const QString &sessionId, int httpCode, const QString &detail) {
        qWarning().noquote() << "[WT-DEGRADED] subsystem=playback reason=segment-delivery session="
                             << sessionId << " code=" << httpCode
                             << " detail=" << (detail.isEmpty() ? QStringLiteral("(none)") : detail);
        if (httpCode == 401) {
            AuthController::instance()->noteUnauthorized();
            setAuthFault(true, detail);
        }
        const QString msg = !detail.isEmpty()
            ? (httpCode == 503
               ? tr("The playback server could not serve this recording (HTTP %1: %2).").arg(httpCode).arg(detail)
               : tr("Could not load recording segments (HTTP %1: %2).").arg(httpCode).arg(detail))
            : tr("The playback server could not serve this recording (HTTP %1).").arg(httpCode);
        emit streamError(sessionId, httpCode, msg);
    }, Qt::QueuedConnection);

    connect(auth, &AuthController::baseUrlChanged, this, [this, auth]() {
        m_baseUrl = auth->baseUrl();
        applyAuthCookie();
        QMetaObject::invokeMethod(m_proxy, "setUpstream", Qt::QueuedConnection, Q_ARG(QString, m_baseUrl));
        QMetaObject::invokeMethod(m_proxy, "setAuthToken", Qt::QueuedConnection, Q_ARG(QString, auth->token()));
    });
    // A silent refresh replaces the token without touching `authenticated` or
    // baseUrl — the two signals below. Without this connection our private NAM
    // and the proxy keep the pre-refresh cookie and every session open 401s.
    connect(auth, &AuthController::tokenChanged, this, [this, auth]() {
        applyAuthCookie();
        QMetaObject::invokeMethod(m_proxy, "setAuthToken", Qt::QueuedConnection, Q_ARG(QString, auth->token()));
    });
    connect(auth, &AuthController::authenticatedChanged, this, [this, auth]() {
        if (auth->authenticated()) {          // (re)login — refresh our + the proxy's cookie
            applyAuthCookie();
            QMetaObject::invokeMethod(m_proxy, "setAuthToken", Qt::QueuedConnection, Q_ARG(QString, auth->token()));
        } else {                              // signed out — drop resolved state
            m_loggedIn = false;
            m_loggingIn = false;
            emit loggedInChanged();
        }
    });
}

PlaybackClient::~PlaybackClient()
{
    if (m_proxyThread) {
        m_proxyThread->quit();
        m_proxyThread->wait(3000);            // m_proxy is deleteLater'd on the thread's finished signal
    }
}

void PlaybackClient::armUnresponsiveAnnounce(QNetworkReply *reply)
{
    if (!reply)
        return;
    auto *t = new QTimer(reply);                 // parented to the reply: dies with it
    t->setSingleShot(true);
    t->setInterval(s_apiAnnounceMs);
    QPointer<QNetworkReply> guard(reply);
    connect(t, &QTimer::timeout, this, [this, guard]() {
        if (guard && guard->isRunning())         // still waiting, not merely slow to parse
            setServerUnresponsive(true);
    });
    t->start();
}

namespace {
// DECIMAL, not binary, because the number has to survive being compared with the
// Finder. macOS has reported decimal MB since 10.6, so a 19,200,000-byte clip is
// "19.2 MB" there; dividing by 1024 and calling it MB showed "18.3 MB" for the same
// file and read as the download having shrunk the clip (operator, 2026-09-23). The
// estimate below is already decimal (Mbit/8), so this makes all three numbers -
// estimate, transfer, and what the Finder shows - one scale.
QString humanBytes(qint64 b)
{
    if (b < 0) return {};
    if (b < 1000) return QStringLiteral("%1 B").arg(b);
    const double kb = b / 1000.0;
    if (kb < 1000) return QStringLiteral("%1 KB").arg(kb, 0, 'f', 0);
    const double mb = kb / 1000.0;
    if (mb < 1000) return QStringLiteral("%1 MB").arg(mb, 0, 'f', 1);
    return QStringLiteral("%1 GB").arg(mb / 1000.0, 0, 'f', 2);
}
}

void PlaybackClient::setExportState(const QString &phase, qreal fraction, const QString &detail)
{
    const bool active = !phase.isEmpty();
    if (active && !m_exportActive)
        m_exportStartedMs = QDateTime::currentMSecsSinceEpoch();
    if (m_exportActive == active && m_exportPhase == phase
        && qFuzzyCompare(m_exportFraction + 2.0, fraction + 2.0) && m_exportDetail == detail)
        return;                                   // nothing a viewer could see changed
    m_exportActive = active;
    m_exportPhase = phase;
    m_exportFraction = active ? fraction : -1;
    m_exportDetail = active ? detail : QString();
    if (!active)
        m_exportStartedMs = 0;
    emit exportStateChanged();
}

void PlaybackClient::setServerUnresponsive(bool v)
{
    if (m_serverUnresponsive == v)
        return;
    m_serverUnresponsive = v;
    if (v)
        qWarning().noquote() << "[WT-DEGRADED] subsystem=playback reason=no-response "
                                "action=still-waiting announce_ms=" << s_apiAnnounceMs
                             << "deadline_ms=" << s_apiDeadlineMs;
    emit serverUnresponsiveChanged();
}

void PlaybackClient::setStatus(const QString &s)
{
    if (m_status == s)
        return;
    m_status = s;
    emit statusChanged();
}

// Mirror the backend session cookie into our private NAM's jar (the login itself
// happens on AuthController's NAM; ours never sees the Set-Cookie).
void PlaybackClient::setAuthFault(bool v, const QString &detail)
{
    if (m_authFault == v && m_authFaultDetail == detail)
        return;
    m_authFault = v;
    m_authFaultDetail = detail;
    if (v)
        qWarning().noquote() << "[WT-DEGRADED] subsystem=playback reason=auth state=FAULT detail="
                             << (detail.isEmpty() ? QStringLiteral("(none)") : detail);
    else
        qInfo().noquote() << "[WT-DEGRADED] subsystem=playback state=CLEARED";
    emit authFaultChanged();
}

void PlaybackClient::applyAuthCookie()
{
    const QString token = AuthController::instance()->token();
    if (token.isEmpty())
        return;
    QNetworkCookie cookie("access_token", token.toUtf8());
    m_nam->cookieJar()->setCookiesFromUrl({cookie}, QUrl(m_baseUrl));
}

void PlaybackClient::ensureReady()
{
    if (m_loggedIn || m_loggingIn)
        return;
    if (!AuthController::instance()->authenticated()) {
        setStatus(QStringLiteral("Not signed in"));
        return;
    }
    m_loggingIn = true;
    setStatus(QStringLiteral("Connecting to cilex-vision…"));
    fetchStreams();
}

void PlaybackClient::fetchStreams()
{
    // /streams IS THE HEAD OF THE FIRST-OPEN CHAIN, which is not obvious from here:
    //   /streams -> camerasResolved -> camId -> fetchCoverage -> dayInfo[].firstMs
    //   -> FAST OPEN. Miss any link and the first day click falls through to the
    //   whole-day manifest (2.25 MB, 2,882 frags).
    // Measured 2026-09-01: camerasResolved landed at 952 / 1,539 / 2,977 / 14,588 ms
    // after start. In the 14,588 ms case coverage was DISPATCHED two seconds after the
    // guard had already clicked — no downstream priority can rescue that, because the
    // request did not exist yet. Same HighPriority treatment as coverage, for the same
    // reason: everything else in the startup burst (snapshots, events) gates pixels
    // that can arrive late; this gates whether playback opens in 3 s or 22 s.
    static const bool pbTime = qEnvironmentVariableIsSet("WT_TRACE")
                               || qEnvironmentVariableIsSet("WT_TTFF_DAYS");
    // SINGLE-FLIGHT, same finding as coverage: measured 2026-09-01, /streams was
    // fetched TWICE per launch (L1 at +10,487 and +34,699 ms), 220 KB each, competing
    // for the same six connections as the request it gates.
    if (m_streamsInflight) {
        if (pbTime)
            qInfo("[PBTIME] streams_dedup (already in flight)");
        return;
    }
    m_streamsInflight = true;
    QNetworkRequest sreq{QUrl(m_baseUrl + "/streams")};
    sreq.setPriority(QNetworkRequest::HighPriority);
    if (pbTime)
        qInfo("[PBTIME] streams_dispatch");
    QElapsedTimer strTimer;
    strTimer.start();
    QNetworkReply *reply = m_nam->get(sreq);
    connect(reply, &QNetworkReply::finished, this, [this, reply, strTimer]() {
        reply->deleteLater();
        m_loggingIn = false;
        m_streamsInflight = false;
        if (pbTime)
            qInfo("[PBTIME] streams_http ms=%lld code=%d bytes=%lld", strTimer.elapsed(),
                  reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(),
                  qint64(reply->bytesAvailable()));
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (code == 401) {
            AuthController::instance()->noteUnauthorized();
            setStatus(QStringLiteral("Not signed in"));
            return;
        }
        const auto arr = QJsonDocument::fromJson(reply->readAll())
                             .object().value("streams").toArray();
        m_ipToCamId.clear();
        m_macToCamId.clear();
        for (const auto &v : arr) {
            const auto o = v.toObject();
            const QString id = o.value("camera_id").toString();
            m_ipToCamId.insert(o.value("ip").toString(), id);
            // camera_id is "<slug>-<machex>"; index by the trailing hex too.
            const int dash = id.lastIndexOf('-');
            if (dash > 0)
                m_macToCamId.insert(id.mid(dash + 1), id);
        }
        // Persist the ip -> camera_id map. It is what the coverage cache is keyed by,
        // and without it that cache cannot be read until /streams answers — measured
        // 2026-09-01 at 1,260-12,352 ms, which made a DISK READ wait on the network and
        // lost the guard's click by 278 ms in one launch. The mapping is stable; when
        // it is stale the live response above overwrites it, and the only consequence
        // is a FAST OPEN window aimed at the wrong camera's instant, which the empty
        // session retry already handles.
        {
            QVariantMap m;
            for (auto it = m_ipToCamId.cbegin(); it != m_ipToCamId.cend(); ++it)
                m.insert(it.key(), it.value());
            QSettings s;
            s.setValue(QStringLiteral("ipToCamId"), m);
        }
        m_loggedIn = true;                   // signed in + streams resolved = ready
        emit loggedInChanged();
        setStatus(QString());
        emit camerasResolved();
        flushPendingSessions();
    });
}

QString PlaybackClient::cameraIdForIp(const QString &ip) const
{
    return m_ipToCamId.value(ip);
}

QString PlaybackClient::cameraIdForMac(const QString &mac) const
{
    QString hex = mac.toLower();
    hex.remove(':').remove('-');
    if (m_macToCamId.contains(hex))
        return m_macToCamId.value(hex);
    return hex.isEmpty() ? QString() : QStringLiteral("hiwatch-") + hex;
}

void PlaybackClient::openSession(const QString &cameraId, const QString &wallStartIso,
                                 const QString &wallEndIso, bool hevcCapable,
                                 const QString &tag)
{
    m_sessionTag = tag;
    if (cameraId.isEmpty()) {
        emit sessionFailed("This camera is not known to the recording backend.", tag);
        return;
    }
    if (!m_loggedIn) {
        if (!AuthController::instance()->authenticated()) {
            emit sessionFailed(QStringLiteral("Not signed in to the recording backend."), tag);
            return;
        }
        // queue: resolve streams, then retry once ready.
        ensureReady();
        connect(this, &PlaybackClient::camerasResolved, this,
                [this, cameraId, wallStartIso, wallEndIso, hevcCapable, tag]() {
                    openSession(cameraId, wallStartIso, wallEndIso, hevcCapable, tag);
                }, Qt::SingleShotConnection);
        return;
    }

    requestSession(cameraId, wallStartIso, wallEndIso, hevcCapable, 0, tag);
}

// `tag` is CAPTURED per request and stamped on this request's own emissions.
// It must NOT read m_sessionTag at reply time: two in-flight opens (a scrub
// re-open racing an earlier open or its retry) would stamp the OLDER session's
// reply with the NEWER tag — the stale session then passes every consumer's
// ownership filter, flips the player's source back, and lands the hero at the
// old window's start, paused (operator screenshots, 2026-08-06).
void PlaybackClient::requestSession(const QString &cameraId, const QString &wallStartIso,
                                    const QString &wallEndIso, bool hevcCapable, int attempt,
                                    const QString &tag)
{
#ifdef Q_OS_MACOS
    // Apple's HLS authoring rules do not allow HEVC in MPEG-TS (HEVC requires fMP4), and
    // review sessions serve HEVC-in-TS (measured 2026-08-17: hevc/Main/2560x1440 in seg .ts).
    // Three decode-level overrides changed nothing on the operator's M1 — the media stack
    // never surfaced a single frame. So declare the truth the contract's flag exists for:
    // this platform cannot play the HEVC variant; ask for H.264. Server-side verified the
    // same evening: hevc_capable=false returns h264/Main (640x360 transcode tier — a playing
    // 360p beats a 1440p poster; the quality-tier conversation belongs to CV, not this flag).
    hevcCapable = false;
#endif
    // Record what we are actually sending, so the export drawer can tell whether the
    // manifest it gets back is capable of testifying about retention at all.
    if (m_sessionHevcCapable != hevcCapable) {
        m_sessionHevcCapable = hevcCapable;
        emit sessionHevcCapableChanged();
    }
    // [PBTIME] pairs with the QML open-path stage logs (see PlaybackScreen.qml).
    static const bool pbTime = qEnvironmentVariableIsSet("WT_TRACE")
                               || qEnvironmentVariableIsSet("WT_TTFF_DAYS");
    QElapsedTimer httpTimer;
    httpTimer.start();
    setStatus(attempt == 0 ? QStringLiteral("Opening session…") : QStringLiteral("Reconnecting…"));
    QNetworkRequest req{QUrl(m_baseUrl + "/review/sessions")};
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    req.setTransferTimeout(s_apiDeadlineMs);
    QJsonObject body{{"camera_id", cameraId},
                     {"wall_start", wallStartIso},
                     {"wall_end", wallEndIso},
                     {"hevc_capable", hevcCapable}};
    // Ask 1 (Cilex Vision route B): request the continuous-timeline manifest so mid-session seeks land
    // without a re-open. Validated (Qt harness: direct seeks land 81% on continuous vs 0% on legacy), so the
    // client now defaults to "continuous"; WT_SEEK_MODE=legacy forces the old per-fragment-discontinuity path.
    QString seekMode = qEnvironmentVariable("WT_SEEK_MODE");
    if (seekMode.isEmpty()) seekMode = QStringLiteral("continuous");
    body["seek_mode"] = seekMode;
    // HEAD SPLIT. An opt-in boolean CV shipped 2026-07-18 for Cilex Pro Mobile
    // (review.py:47-52): a window whose head lands mid-segment serves fragment 0 as a
    // trimmed ~1.2 s piece followed by the trimmed remainder. "Watchtower's default
    // sessions are untouched" — and we had never sent it; a grep of src/ and qml/ found
    // zero occurrences until now (Linux dev box, letter 2026-08-30).
    //
    // It targets the one thing measured to gate the first frame. The player waits for
    // ONE COMPLETE segment and renders ~220 ms later, and ours is ~6.7 MB, which at the
    // booth's measured ~13.5 Mbit/s is ~4.0 s of pure transfer. On the pilot,
    // head_split takes frag0 from 2,587,820 B to 330,316 B — 7.8x. Note their code
    // comment says 10-40 KB; that was mobile's ladder, ours is 1440p, so 330 KB.
    //
    // This is the server-side version of the split I tried and failed to emulate
    // client-side on 2026-08-31 (truncating the body and aborting upstream made TTFF
    // WORSE — see docs/perf/2026-08-31-*.md §10). Done properly it costs no extra
    // request, loses no footage, and churns no connection.
    //
    // NOW ON BY DEFAULT — but it was OFF for several hours first, and the reason is
    // worth keeping. When we first sent it (2026-08-31) the flag engaged and the trimmed
    // fragment was then never served: `seg/0.ts` returned 503 with a 64-byte body, 11-13
    // times per open, and NO first frame at all. Our 503 path is built for CV's
    // documented "a cold fragment remuxes sub-second, then 200"; that never came.
    // Default-on at that moment would have taken historic playback away from the guards
    // on the only station in production.
    //
    // CV root-caused it from our `frag0s=1.200` signal within the hour: one ffmpeg was
    // running TWO libx264 encoders at source resolution, and review sources are
    // 2560x1440 HEVC, so the process was SIGKILLed by the cgroup
    // (memcg OOM, anon-rss 1,276,060 kB against a 1,536 MB cap → "head-pieces failed
    // rc=-9"). It had only ever been exercised on the mobile ladder, where the source is
    // a small rendition and two encoder contexts fit. They now run two sequential passes.
    //
    // RE-MEASURED HERE AFTER THEIR FIX, which is the condition they asked for before we
    // trusted it. Instant-open path, live pilot, arms alternating:
    //
    //     head_split   frag0s=1.200   seg0 200   1,419,776 B in 1,307 ms
    //                  frag0s=1.200   seg0 200   1,168,420 B in   742 ms
    //     control      frag0s=18.927  seg0 200   7,432,016 B in 5,159 ms
    //                  frag0s= 7.927  seg0 200   7,425,248 B in 5,693 ms
    //                  frag0s=25.924  seg0 200   7,160,920 B in 4,315 ms
    //
    // 2/2 engaged opens served cleanly, zero 503s. **Segment 0 falls from ~5,050 ms to
    // ~1,000 ms** — about four seconds off the single dominant cost on the open path,
    // and throughput is unchanged (~13 Mbit/s either way), so the win is purely fewer
    // bytes, which is exactly what it claims to be.
    //
    // WT_PB_NO_HEAD_SPLIT=1 reverts. If historic playback ever dies with repeated 503s
    // on seg/0.ts, that is this: set it in the booth's warden.conf APP_ENV and restart
    // Warden. The live wall does not use review sessions and is unaffected either way.
    //
    // ...AND NEVER ON AN HEVC SESSION (2026-09-29, the operator's Colour clip on 10 Улица 4:
    // "about 13 seconds in the video fast forwards to the end ... turning absolutely black").
    // What the measurement above missed -- it timed segment 0 and never played across the
    // joint after it: the server cuts BOTH head pieces with libx264 (playback-service
    // cache.py, since 2026-07-18, built for mobile's H.264), while an hevc_capable session's
    // other fragments are the HEVC main, stream-copied. The codec changes at the joint with
    // no marker, and the libav HLS demuxer our player uses cannot cross it. Measured on that
    // clip, read-only (session 2a76f220, 17:56:18-17:58:27Z): pieces 0-1 h264, 2-5 hevc;
    // ffmpeg decoded 224 frames (14.75 s) and then refused all 1,768 HEVC packets --
    // with an EXT-X-DISCONTINUITY inserted too. The same window WITHOUT head_split: all 5
    // fragments hevc, 2,280 frames, 0 errors. So the first frame costs the whole first
    // segment again on Linux and Windows; a clip that stops at 15 s cost far more. The Mac
    // asks for H.264 (hevcCapable is false there, above), so its pieces match and it keeps
    // the split.
    if (!qEnvironmentVariableIsSet("WT_PB_NO_HEAD_SPLIT") && !hevcCapable)
        body["head_split"] = true;
    if (pbTime) {
        auto *sharedNam = AuthController::instance()->nam();
        const QString host = QUrl(m_baseUrl).host();
        qInfo("[PBTIME] session_dispatch inflight_own=%d inflight_shared=%d",
              runningTo(m_nam, host),
              m_nam == sharedNam ? -1 : runningTo(sharedNam, host));
    }
    // This jump abandons whatever session was open; its read-ahead is now pure waste
    // and is what starves this new one. Drop it before the new fetches start.
    if (m_proxy)
        QMetaObject::invokeMethod(m_proxy, "cancelPrefetches", Qt::QueuedConnection);
    QNetworkReply *reply = m_nam->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
    armUnresponsiveAnnounce(reply);
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, cameraId, wallStartIso, wallEndIso, hevcCapable, attempt, httpTimer, tag]() {
        reply->deleteLater();
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray raw = reply->readAll();
        if (pbTime) {
            // Server-Timing is CV's OWN decomposition of this request and has shipped
            // on every response since 2026-07-11 (CV letter 2026-08-29 §3). Session
            // creation is now the largest single item on the open path — measured
            // 2026-08-31: 7,785 / 7,714 / 7,481 ms for 2,010 / 48,481 / 2,252,683
            // byte responses, i.e. payload-independent and therefore not transfer.
            // Without their serve= term we cannot say whether that is CV's processing
            // or the link, and would be guessing at the biggest number we have.
            const QByteArray st = reply->rawHeader("Server-Timing");
            qInfo("[PBTIME] session_http ms=%lld code=%d bytes=%lld attempt=%d st=[%s]",
                  (long long)httpTimer.elapsed(), code, (long long)raw.size(), attempt,
                  st.constData());
        }
        if (code != 200) {
            // 401 = auth. Silence here is the 2026-08-10 P0: playback died and
            // nothing anywhere said so. Ask AuthController for one refresh and
            // retry ONCE with the new cookie; only then call it a fault.
            if (code == 401 && attempt < 3) {
                qWarning().noquote() << "[WT-DEGRADED] subsystem=playback reason=auth "
                                        "action=refresh-and-retry attempt=" << attempt;
                AuthController::instance()->noteUnauthorized();
                QTimer::singleShot(1200, this, [this, cameraId, wallStartIso, wallEndIso, hevcCapable, tag]() {
                    applyAuthCookie();                       // pick up whatever the refresh produced
                    requestSession(cameraId, wallStartIso, wallEndIso, hevcCapable, 3, tag);
                });
                return;
            }
            if (code == 401) {                               // refresh did not help: SAY SO, loudly
                setAuthFault(true, wt::localisedServerError(raw));
            }
            // code 0 = no HTTP response (transport failure: timeout / unreachable /
            // reset). Usually transient — retry a couple of times with a short
            // backoff before surfacing the failure (a plain HTTP POST, no pipeline
            // teardown involved, so retrying here is safe).
            // SAY IT ON THE FIRST ABORT rather than after the ladder exhausts. Three
            // attempts at s_apiTimeoutMs is ~91 s of silence, and silence is the fault
            // the operator actually reported on 2026-09-22 - a spinner a guard cannot
            // tell from a hung app. The retries continue underneath, so a transient
            // blip still self-heals with nothing said and nothing for anyone to do.
            if (code == 0) {
                qWarning("[WT-NETERR] session transport failure err=%d (%s)",
                         int(reply->error()), qUtf8Printable(reply->errorString()));
                setServerUnresponsive(true);
            }
            // DO NOT RETRY OUR OWN TIMEOUT. code 0 covers two different worlds and they
            // deserve opposite treatment. Refused / reset / unreachable means the request
            // was never taken: nothing ran, retrying is cheap and usually wins. But
            // OperationCanceledError here is OUR transfer budget firing, and that means
            // the server has HELD this POST for s_apiTimeoutMs and may well have created
            // the very session we would be asking for again. Re-sending would triple a
            // WRITE against a backend that is by hypothesis already struggling, and each
            // abandoned attempt is one more orphaned review session - the exact shape the
            // read-ahead fix removed earlier today. One attempt, then say so.
            // (Raised by the Linux dev box on 2026-09-22, reviewing the budget change.)
            // Qt 6.11 reports a transfer-timeout abort as TimeoutError (4), NOT
            // OperationCanceledError - measured here 2026-09-22 after the first cut of
            // this guard silently never matched and the ladder still fired three times.
            const auto netErr = reply->error();
            const bool ourTimeout = netErr == QNetworkReply::TimeoutError
                                 || netErr == QNetworkReply::OperationCanceledError;
            if (code == 0 && !ourTimeout && attempt < 2) {
                QTimer::singleShot(500, this, [this, cameraId, wallStartIso, wallEndIso, hevcCapable, attempt, tag]() {
                    requestSession(cameraId, wallStartIso, wallEndIso, hevcCapable, attempt + 1, tag);
                });
                return;
            }
            if (ourTimeout)
                qWarning("[WT-DEGRADED] subsystem=playback reason=budget-expired ms=%d "
                         "action=giving-up (not retried: one queue position, and the POST "
                         "may already have made a session)", s_apiDeadlineMs);
            const QString detail = wt::localisedServerError(raw);
            const QString msg = !detail.isEmpty() ? detail
                        : ourTimeout ? tr("The recording backend did not answer within %1 s.")
                                          .arg(s_apiDeadlineMs / 1000)
                        : code == 0 ? QStringLiteral("Couldn't reach the recording backend (%1).").arg(reply->errorString())
                        : QStringLiteral("Session error (%1).").arg(code);
            emit sessionFailed(msg, tag);
            setStatus(QString());
            return;
        }
        setServerUnresponsive(false);            // it answered; drop the banner
        const auto obj = QJsonDocument::fromJson(raw).object();
        const QString sid = obj.value("session_id").toString();
        if (sid.isEmpty()) {
            // Same rule as the mosaic path below: a 200 carrying no session is a failure,
            // not a session with no name. Without this the playhead would open against an
            // empty id and every later call would 404 with no stated cause.
            emit sessionFailed(tr("The server accepted the request but returned no session."),
                               tag);
            return;
        }
        const auto man = obj.value("manifest").toObject();
        const auto fragsArr = man.value("fragments").toArray();
        // Fragments cross the C++→QML boundary as POSITIONAL PRIMITIVE ROWS
        // [cs, ce, wsMs, weMs, disc, boundary, codec, tier, resolution, stream_type],
        // pre-filtered to availability=="ready" — NOT per-fragment QVariantMaps.
        // Marshalling thousands of maps builds a huge QV4 heap graph (a
        // VariantAssociation wrapper + key strings per map, Qt ≥6.10); under session
        // churn that accumulation made a forced QML GC drain its mark stack for
        // MINUTES on the GUI thread — the rare "GUI wedge" (HANG #1, 2026-07-02 night
        // soak; live stack captured 2026-07-03: runGC→MarkStack::drain inside this
        // signal's fromQVariantMap). Every consumer dropped non-ready rows and used
        // only these ten fields, so nothing is lost — and the payload shrinks ~50×.
        // See docs/perf/2026-07-03-night-soak-gui-wedge.prompt.md.
        QVariantList frags;
        double compactDuration = 0.0;
        for (const auto &fv : fragsArr) {
            const auto fo = fv.toObject();
            if (fo.value("availability").toString() != QLatin1String("ready"))
                continue;
            const double ce = fo.value("compact_end").toDouble();
            compactDuration = qMax(compactDuration, ce);
            frags.append(QVariant(QVariantList{
                fo.value("compact_start").toDouble(), ce,
                double(QDateTime::fromString(wt::wireInstant(fo.value("wall_start"), "review.fragment.wall_start"),
                                             Qt::ISODateWithMs).toMSecsSinceEpoch()),
                double(QDateTime::fromString(wt::wireInstant(fo.value("wall_end"), "review.fragment.wall_end"),
                                             Qt::ISODateWithMs).toMSecsSinceEpoch()),
                fo.value("discontinuity").toBool(),
                fo.value("boundary").toString(),
                fo.value("codec").toString(),
                fo.value("tier").toString(),
                fo.value("resolution").toString(),
                fo.value("stream_type").toString()}));
        }
        QVariantMap meta;
        meta["wall_start"] = wt::wireInstant(man.value("wall_start"), "review.wall_start");
        meta["wall_end"] = wt::wireInstant(man.value("wall_end"), "review.wall_end");
        meta["clipped_to_finalized"] = man.value("clipped_to_finalized").toBool();
        meta["live_gap_s"] = man.value("live_gap_s").toDouble();
        // manifest "events" deliberately NOT forwarded: no QML consumer exists, and on
        // heavy days it was hundreds more QVariantMaps of pure GC load per open.
        meta["seek_mode"] = man.value("seek_mode").toString();   // "continuous" ⇒ client may seek directly within a run
        setStatus(QString());
        setAuthFault(false, QString());                      // playback is demonstrably authorised again
        // Fetch the media playlist NOW, on the proxy thread, so the player's own
        // request — which blocks Qt's GUI thread inside setSource — is answered from
        // memory. We are ~225 ms into the jump here; the player asks a few ms later.
        if (m_proxy && !sid.isEmpty())
            QMetaObject::invokeMethod(m_proxy, "prewarmPlaylist", Qt::QueuedConnection,
                                      Q_ARG(QString, QStringLiteral("/review/sessions/") + sid
                                                     + QStringLiteral("/playlist.m3u8")));
        emit sessionReady(sid, compactDuration, frags, meta, tag);
    });
}

namespace {
QMutex s_thumbMx;
QHash<QString, QImage> s_thumbTiles;      // "<tag>#<index>" → decoded tile
}

QImage PlaybackClient::thumbTile(const QString &key)
{
    QMutexLocker l(&s_thumbMx);
    return s_thumbTiles.value(key);
}

void PlaybackClient::fetchThumbnails(const QString &cameraId, const QString &tag,
                                     const QString &wallStartIso, const QString &wallEndIso,
                                     int count, int height,
                                     const QString &precision, const QString &format)
{
    if (cameraId.isEmpty() || !m_loggedIn)
        return;
    QUrl url(m_baseUrl + "/review/thumbnails");
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("camera_id"), cameraId);
    q.addQueryItem(QStringLiteral("wall_start"), wallStartIso);   // Z-suffixed UTC (contract: +00:00 422s)
    q.addQueryItem(QStringLiteral("wall_end"), wallEndIso);
    q.addQueryItem(QStringLiteral("count"), QString::number(count));
    q.addQueryItem(QStringLiteral("height"), QString::number(height));
    q.addQueryItem(QStringLiteral("precision"), precision);
    if (format != QLatin1String("json"))
        q.addQueryItem(QStringLiteral("format"), format);
    url.setQuery(q);
    QNetworkReply *reply = m_nam->get(QNetworkRequest{url});
    connect(reply, &QNetworkReply::finished, this, [this, reply, cameraId, tag]() {
        reply->deleteLater();
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        static const bool trace = qEnvironmentVariableIsSet("WT_TRACE");
        if (trace) {
            const QByteArray st = reply->rawHeader("Server-Timing");
            qInfo().noquote() << QStringLiteral("[THUMBS] tag=%1 code=%2 Server-Timing=%3")
                                 .arg(tag).arg(code).arg(QString::fromLatin1(st));
        }
        if (code != 200) {
            emit thumbnailsReady(cameraId, tag, {}, {});          // honest empty — caller shows nothing
            return;
        }
        const auto obj = QJsonDocument::fromJson(reply->readAll()).object();
        // Decode ONCE here (sheet or per-tile b64), crop tiles, and hand QML
        // provider URLs — per-tile x/width read off the metadata (NOT uniform;
        // mixed aspect ratios are legitimate), gaps never occupy a sheet slot.
        // sprite is an OBJECT {jpeg_b64,width,height} (probed live 2026-07-12).
        const QString spriteB64 = obj.value(QStringLiteral("sprite")).toObject()
                                     .value(QStringLiteral("jpeg_b64")).toString();
        QImage sheet;
        if (!spriteB64.isEmpty())
            sheet = QImage::fromData(QByteArray::fromBase64(spriteB64.toLatin1()), "JPG");
        QVariantList tiles;
        int idx = 0;
        for (const auto &tv : obj.value(QStringLiteral("thumbnails")).toArray()) {
            const auto to = tv.toObject();
            QVariantMap t;
            t.insert(QStringLiteral("wallTime"),
                     wt::wireInstant(to.value(QStringLiteral("wall_time")), "review.wall_time"));
            t.insert(QStringLiteral("reason"), to.value(QStringLiteral("reason")).toString());
            QImage tileImg;
            const QString b64 = to.value(QStringLiteral("jpeg_b64")).toString();
            if (!b64.isEmpty())
                tileImg = QImage::fromData(QByteArray::fromBase64(b64.toLatin1()), "JPG");
            else if (!sheet.isNull() && to.contains(QStringLiteral("x")))
                tileImg = sheet.copy(to.value(QStringLiteral("x")).toInt(), 0,
                                     to.value(QStringLiteral("width")).toInt(), sheet.height());
            if (!tileImg.isNull()) {
                // URL-proof key: '#' becomes a fragment, '|' is illegal in URLs —
                // both truncate/mangle the provider id (tiles paint dark filler).
                // A hash of the tag sidesteps every reserved character forever.
                const QString key = QString::number(qHash(tag)) + QStringLiteral("_") + QString::number(idx);
                {
                    QMutexLocker l(&s_thumbMx);
                    s_thumbTiles.insert(key, tileImg);
                    // bound the store: drop oldest-ish beyond 256 entries
                    while (s_thumbTiles.size() > 256)
                        s_thumbTiles.erase(s_thumbTiles.begin());
                }
                t.insert(QStringLiteral("tileUrl"), QStringLiteral("image://thumbtile/") + key);
            } else {
                t.insert(QStringLiteral("tileUrl"), QString());
            }
            tiles.append(t);
            ++idx;
        }
        emit thumbnailsReady(cameraId, tag, tiles, QString());
    });
}

void PlaybackClient::fetchCoverage(const QString &cameraId)
{
    if (cameraId.isEmpty())
        return;
    // COVERAGE IS ON THE CRITICAL PATH FOR THE FIRST OPEN, which is not obvious from
    // here. Without dayInfo[date].firstMs the FAST OPEN gate cannot fire, so the first
    // day click falls through to the whole-day manifest — 2.25 MB / 2,882 fragments —
    // and measures 14,025-22,833 ms against 3,745-7,123 ms when coverage HAD landed
    // first (covab, 2026-09-01). A 2,500 ms wait for it timed out 2 times out of 2.
    //
    // So the question is where those 12+ seconds go: waiting to DISPATCH (this call
    // defers until camerasResolved, which queues behind the startup burst) or waiting
    // on CV. Two separate marks, because they have two different owners.
    static const bool pbTime = qEnvironmentVariableIsSet("WT_TRACE")
                               || qEnvironmentVariableIsSet("WT_TTFF_DAYS");
    if (!m_loggedIn) {
        if (!AuthController::instance()->authenticated())
            return;
        ensureReady();
        if (pbTime)
            qInfo("[PBTIME] coverage_deferred cam=%s (awaiting camerasResolved)",
                  qUtf8Printable(cameraId));
        connect(this, &PlaybackClient::camerasResolved, this,
                [this, cameraId]() { fetchCoverage(cameraId); },
                Qt::SingleShotConnection);
        return;
    }
    // SINGLE-FLIGHT. Three QML callers fire within microseconds of camerasResolved —
    // onCamIdChanged (PlaybackScreen.qml:67), openFor (:721) and onCamerasResolved
    // (:1223) — so every screen entry issued TWO identical requests ~2 ms apart
    // (measured 2026-09-01: two coverage_http responses per launch, every launch).
    // The duplicate is not just waste: Qt caps us at 6 connections per host and we
    // already run inflight_shared=6 at that moment, so the second copy competes with
    // the first for the slot that the first open is waiting on. The once-a-minute
    // refresh timer (:695) can overlap a slow one for the same reason.
    if (m_coverageInflight.contains(cameraId)) {
        if (pbTime)
            qInfo("[PBTIME] coverage_dedup cam=%s (already in flight)", qUtf8Printable(cameraId));
        return;
    }
    QUrl url(m_baseUrl + "/review/coverage");
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("camera_id"), cameraId);
    q.addQueryItem(QStringLiteral("tz"), operatorTz());
    url.setQuery(q);
    if (pbTime)
        qInfo("[PBTIME] coverage_dispatch cam=%s", qUtf8Printable(cameraId));
    QNetworkRequest req{url};
    // This 1,051-byte response gates FAST OPEN on the first day-open; everything
    // else in the startup burst (snapshots, events) gates only pixels that can
    // arrive late. Measured 9,847 ms under the burst against 1,030 ms idle, and in
    // one launch it lost the race to the guard's click by 228 ms.
    req.setPriority(QNetworkRequest::HighPriority);
    req.setTransferTimeout(s_apiDeadlineMs);
    QElapsedTimer covTimer;
    covTimer.start();
    m_coverageInflight.insert(cameraId);
    QNetworkReply *reply = m_nam->get(req);
    armUnresponsiveAnnounce(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply, cameraId, covTimer]() {
        reply->deleteLater();
        m_coverageInflight.remove(cameraId);
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (pbTime) {
            const QByteArray st = reply->rawHeader("Server-Timing");
            qInfo("[PBTIME] coverage_http ms=%lld code=%d bytes=%lld st=[%s]",
                  covTimer.elapsed(), code, qint64(reply->bytesAvailable()), st.constData());
        }
        if (code != 200) {
            // Endpoint not shipped yet (404) or error: honest pending state.
            // code 0 is specifically "no HTTP response" - timed out, unreachable or
            // reset - which is the banner's condition; a 404/500 is the server
            // answering, however unhelpfully, so it must not raise it.
            if (code == 0)
                setServerUnresponsive(true);
            emit coverageReady(cameraId, false, 0, {});
            return;
        }
        setServerUnresponsive(false);
        const auto obj = QJsonDocument::fromJson(reply->readAll()).object();
        const int retentionDays = obj.value("retention_days").toInt();
        QVariantList days;
        for (const auto &dv : obj.value("days").toArray())
            days.append(dv.toObject().toVariantMap());
        // PERSIST, because a PAST day's coverage is immutable and this query is
        // expensive. CV's own Server-Timing reports db;dur 5,956-24,329 ms to produce
        // ~1 KB for cameras=1 days=5 (measured 2026-09-01), and that wait sits on the
        // critical path of the guard's FIRST open: without dayInfo[date].firstMs the
        // day click falls back to the whole-day manifest. A day that has ENDED cannot
        // change its first-footage instant, so re-deriving it from the database on
        // every app start is paying 24 s for a fact this station already learned.
        // Read back by cachedCoverageDays(); see the honesty note there.
        {
            QSettings s;
            s.beginGroup(QStringLiteral("coverageCache"));
            s.setValue(cameraId, QJsonDocument(obj).toJson(QJsonDocument::Compact));
            s.endGroup();
        }
        emit coverageReady(cameraId, true, retentionDays, days);
    });
}

// Last known coverage for this camera, from disk. Used ONLY to give the FAST OPEN
// gate a target instant on the first day click, while the live request is still in
// CV's database (5,956-24,329 ms of db;dur, measured 2026-09-01).
//
// THE HONESTY BOUNDARY, and it is deliberate: this NEVER feeds the calendar ribbon,
// the coverage dots, or the "No footage recorded on this day" short-circuit. Those
// keep waiting for the live answer, because a cached day could have rolled out of
// retention or gained footage since, and claiming either from disk would be
// inventing a state. Being wrong about the OPEN TARGET is self-correcting — the
// session simply comes back empty and the existing retry re-opens — while being
// wrong about "this day has no footage" is a lie told to a guard.
//
// Entries older than the retention window are dropped on read: past that horizon
// the recording is genuinely gone, so a stale `first` would aim the window at
// footage that no longer exists.
// The camera id we last saw for this IP, from disk. Lets the coverage cache be read
// with NO network at all, instead of waiting on /streams to resolve the same mapping.
QString PlaybackClient::cachedCameraIdForIp(const QString &ip) const
{
    if (ip.isEmpty())
        return {};
    QSettings s;
    return s.value(QStringLiteral("ipToCamId")).toMap().value(ip).toString();
}

QVariantList PlaybackClient::cachedCoverageDays(const QString &cameraId, int retentionDays) const
{
    if (cameraId.isEmpty())
        return {};
    QSettings s;
    s.beginGroup(QStringLiteral("coverageCache"));
    const QByteArray raw = s.value(cameraId).toByteArray();
    s.endGroup();
    if (raw.isEmpty())
        return {};
    const QDate horizon = QDate::currentDate().addDays(-qMax(1, retentionDays));
    QVariantList out;
    for (const auto &dv : QJsonDocument::fromJson(raw).object().value("days").toArray()) {
        const auto o = dv.toObject();
        const QDate d = QDate::fromString(o.value("date").toString(), Qt::ISODate);
        if (!d.isValid() || d < horizon)
            continue;
        out.append(o.toVariantMap());
    }
    return out;
}

void PlaybackClient::openMosaicSession(const QStringList &cameraIds, const QString &wallStartIso,
                                       const QString &wallEndIso, int cols, int rows,
                                       const QString &replaces, int prewarmAt)
{
    if (cameraIds.isEmpty()) {
        emit mosaicSessionFailed(QStringLiteral("No cameras selected for the wall."), false);
        return;
    }
    if (!m_loggedIn) {
        if (!AuthController::instance()->authenticated()) {
            emit mosaicSessionFailed(QStringLiteral("Not signed in to the recording backend."), false);
            return;
        }
        ensureReady();
        connect(this, &PlaybackClient::camerasResolved, this,
                [this, cameraIds, wallStartIso, wallEndIso, cols, rows, replaces, prewarmAt]() {
                    openMosaicSession(cameraIds, wallStartIso, wallEndIso, cols, rows, replaces, prewarmAt);
                }, Qt::SingleShotConnection);
        return;
    }
    setStatus(QStringLiteral("Opening wall session…"));
    QNetworkRequest req{QUrl(m_baseUrl + "/review/mosaic-sessions")};
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    // BOUNDED, as of 2026-09-24. The deadline above was added for "the two calls a
    // stalled backend leaves the operator staring at" -- the single-camera session
    // POST (line ~455) and the coverage GET (~825) -- and the WALL's two calls were
    // never given it. So the one screen that opens sixteen cameras at once was the
    // only one that could hang forever: when CV stalled ~111 s on 2026-09-22 this
    // POST would have sat there silently with no error and no bound, which is the
    // exact failure that fix existed to end.
    req.setTransferTimeout(s_apiDeadlineMs);
    QJsonArray ids;
    for (const QString &id : cameraIds) ids.append(id);
    // 2026-09-08 soak: reap the session a PREVIOUS process left behind. A crash (three of the
    // four baseline wall runs that got a session died in the FFmpeg VA-API path) cannot
    // dispose its session, and its 6 h render chase then runs on for everyone: the next
    // cycle's mosaic create went from 275 ms to 19.8-22.4 s and a bounded single-camera
    // session from 0.6 s to 28 s (docs/perf/2026-09-08-ttff-soak/). The id is persisted at
    // create and cleared by disposeMosaicSession(); anything still on disk here is an orphan.
    {
        QSettings st;
        const QString orphan = st.value(QStringLiteral("mosaic/lastSession")).toString();
        if (!orphan.isEmpty() && orphan != replaces) {
            qInfo("[WALL] reaping orphaned mosaic session %s left by a previous process", qUtf8Printable(orphan.left(8)));
            disposeMosaicSession(orphan);
        }
    }
    QJsonObject body{{"camera_ids", ids}, {"wall_start", wallStartIso}, {"wall_end", wallEndIso}};
    if (cols > 0 && rows > 0)
        body.insert("layout", QJsonObject{{"cols", cols}, {"rows", rows}});
    if (!replaces.isEmpty())                 // B2a: reap the prior session on open
        body.insert("replaces", replaces);
    if (prewarmAt >= 0)                       // B3: warm around this fragment on create
        body.insert("prewarm_at", prewarmAt);
    // TIMED: this is the single most expensive call the wall makes, and it was not
    // measured. The orphan note above records it going from 275 ms to 19.8-22.4 s
    // when a previous process left a session behind — a 72x swing that only ever
    // surfaced because a soak happened to be running. Now every open says so.
    QElapsedTimer mosTimer;
    mosTimer.start();
    const int nCams = cameraIds.size();
    QNetworkReply *reply = m_nam->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, mosTimer, nCams]() {
        reply->deleteLater();
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray raw = reply->readAll();
        const qint64 ms = mosTimer.elapsed();
        qInfo("[PBTIME] mosaic_http cams=%d ms=%lld code=%d bytes=%lld%s",
              nCams, ms, code, qint64(raw.size()), ms > 300 ? " SLOW" : "");
        setStatus(QString());
        if (code != 200) {
            // 404 = the mosaic endpoint isn't deployed yet → honest "pending"
            // (not an error). Any other code is a real failure to surface.
            const bool pending = (code == 404);
            QString detail = wt::localisedServerError(raw);
            emit mosaicSessionFailed(
                pending ? QStringLiteral("backend compositing pending")
                        : (detail.isEmpty() ? QStringLiteral("Wall session error (%1).").arg(code) : detail),
                pending);
            return;
        }
        // A 200 WITH NOTHING IN IT IS NOT A SESSION. cilex-vision's serve hop forwards an
        // upstream status verbatim and has no zero-byte guard on the composite path (their
        // 2026-08-29 mosaic letter §4, still open on their side as of 2026-09-22), so a
        // success-shaped reply can carry an empty or unparseable body. Without this the
        // empty session_id was written over `mosaic/lastSession` — destroying the id of a
        // real session — and then emitted as READY with no grid, no cells and no fragments:
        // a working-looking wall with nothing behind it. Fail honestly instead.
        const auto obj = QJsonDocument::fromJson(raw).object();
        const QString sid = obj.value("session_id").toString();
        if (sid.isEmpty()) {
            emit mosaicSessionFailed(
                tr("The server accepted the request but returned no wall session."), false);
            return;
        }
        {
            QSettings st;                                            // see the orphan note above
            st.setValue(QStringLiteral("mosaic/lastSession"), sid);
            st.sync();   // NOW, not at destruction: a crash is exactly when this must already be on disk
                         // (validation cycle 2: the id from the crashed cycle 1 never reached disk)
        }
        const auto grid = obj.value("grid").toObject().toVariantMap();
        QVariantList cells;
        for (const auto &cv : obj.value("cells").toArray())
            cells.append(cv.toObject().toVariantMap());
        const auto man = obj.value("manifest").toObject();
        QVariantList frags;
        double compactDuration = 0.0;
        for (const auto &fv : man.value("fragments").toArray()) {
            const auto fo = fv.toObject();
            frags.append(fo.toVariantMap());
            if (fo.value("availability").toString() == "ready")
                compactDuration = qMax(compactDuration, fo.value("compact_end").toDouble());
        }
        QVariantMap meta;
        meta["wall_start"] = wt::wireInstant(man.value("wall_start"), "review.wall_start");
        meta["wall_end"] = wt::wireInstant(man.value("wall_end"), "review.wall_end");
        meta["clipped_to_finalized"] = man.value("clipped_to_finalized").toBool();
        meta["live_gap_s"] = man.value("live_gap_s").toDouble();
        emit mosaicSessionReady(sid, grid, cells, compactDuration, frags, meta);
    });
}

void PlaybackClient::disposeMosaicSession(const QString &sessionId)
{
    if (sessionId.isEmpty() || !m_loggedIn)
        return;
    QNetworkRequest req{QUrl(m_baseUrl + "/review/mosaic-sessions/" + sessionId)};
    QNetworkReply *reply = m_nam->deleteResource(req);
    connect(reply, &QNetworkReply::finished, reply, &QNetworkReply::deleteLater);   // fire-and-forget
    {
        QSettings st;                                                // disposed = no longer an orphan
        if (st.value(QStringLiteral("mosaic/lastSession")).toString() == sessionId)
            st.remove(QStringLiteral("mosaic/lastSession"));
    }
}

void PlaybackClient::prewarmMosaic(const QString &sessionId, int atFrag, int ahead)
{
    if (sessionId.isEmpty() || atFrag < 0 || !m_loggedIn)
        return;
    QNetworkRequest req{QUrl(m_baseUrl + "/review/mosaic-sessions/" + sessionId + "/prewarm")};
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    QJsonObject body{{"at_frag", atFrag}};
    if (ahead > 0)
        body.insert("ahead", ahead);
    QNetworkReply *reply = m_nam->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, reply, &QNetworkReply::deleteLater);   // fire-and-forget (202)
}

void PlaybackClient::fetchCoverageUnion(const QStringList &cameraIds)
{
    if (cameraIds.isEmpty())
        return;
    if (!m_loggedIn) {
        if (!AuthController::instance()->authenticated()) {
            emit coverageUnionReady(false, 0, {});
            return;
        }
        ensureReady();
        connect(this, &PlaybackClient::camerasResolved, this,
                [this, cameraIds]() { fetchCoverageUnion(cameraIds); }, Qt::SingleShotConnection);
        return;
    }
    QUrl url(m_baseUrl + "/review/coverage");
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("camera_ids"), cameraIds.join(','));
    q.addQueryItem(QStringLiteral("tz"), operatorTz());
    url.setQuery(q);
    QNetworkReply *reply = m_nam->get(QNetworkRequest{url});
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (code != 200) {
            emit coverageUnionReady(false, 0, {});   // endpoint not shipped → honest pending
            return;
        }
        const auto obj = QJsonDocument::fromJson(reply->readAll()).object();
        const int retentionDays = obj.value("retention_days").toInt();
        QVariantList unionDays;
        for (const auto &dv : obj.value("union").toArray())
            unionDays.append(dv.toString());
        emit coverageUnionReady(true, retentionDays, unionDays);
    });
}

void PlaybackClient::fetchTimeline(const QString &cameraId, const QString &startIso,
                                   const QString &endIso, int buckets)
{
    if (cameraId.isEmpty() || startIso.isEmpty() || endIso.isEmpty())
        return;
    if (!m_loggedIn) {
        if (!AuthController::instance()->authenticated())
            return;
        ensureReady();
        connect(this, &PlaybackClient::camerasResolved, this,
                [this, cameraId, startIso, endIso, buckets]() {
                    fetchTimeline(cameraId, startIso, endIso, buckets);
                }, Qt::SingleShotConnection);
        return;
    }
    QUrl url(m_baseUrl + "/events/timeline");
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("start"), startIso);
    q.addQueryItem(QStringLiteral("end"), endIso);
    q.addQueryItem(QStringLiteral("camera_ids"), cameraId);
    if (buckets > 0)
        q.addQueryItem(QStringLiteral("buckets"), QString::number(buckets));
    url.setQuery(q);
    // TIMED because the wall fires this ONCE PER CAMERA — sixteen of them back to
    // back right after the mosaic create (WallPlayback.loadWallTimeline). Until
    // 2026-09-24 nothing on the wall's own path was instrumented at all: the two
    // calls it actually makes, the mosaic create and this, were the only ones in
    // the client with no [PBTIME] line, so "the wall is slow" had no evidence
    // behind it either way. SLOW marks the operator's 300 ms threshold.
    QElapsedTimer tlTimer;
    tlTimer.start();
    QNetworkRequest tlReq{url};
    tlReq.setTransferTimeout(s_apiDeadlineMs);   // see the mosaic note: the wall's calls were unbounded
    QNetworkReply *reply = m_nam->get(tlReq);
    connect(reply, &QNetworkReply::finished, this, [this, reply, cameraId, tlTimer, buckets]() {
        reply->deleteLater();
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const qint64 ms = tlTimer.elapsed();
        if (code == 401)
            AuthController::instance()->noteUnauthorized();
        if (code != 200) {
            qInfo("[PBTIME] timeline_http cam=%s ms=%lld code=%d FAILED%s",
                  qUtf8Printable(cameraId), ms, code, ms > 300 ? " SLOW" : "");
            emit timelineReady(cameraId, QStringLiteral("error"), {});
            return;
        }
        const QByteArray raw = reply->readAll();
        const auto obj = QJsonDocument::fromJson(raw).object();
        const QString mode = obj.value("mode").toString();
        QVariantList blocks;
        for (const auto &bv : obj.value("cameras").toObject().value(cameraId).toArray())
            blocks.append(bv.toObject().toVariantMap());
        qInfo("[PBTIME] timeline_http cam=%s ms=%lld code=%d bytes=%lld mode=%s buckets=%d blocks=%lld%s",
              qUtf8Printable(cameraId), ms, code, qint64(raw.size()),
              qUtf8Printable(mode), buckets, qint64(blocks.size()),
              ms > 300 ? " SLOW" : "");
        emit timelineReady(cameraId, mode, blocks);
    });
}

void PlaybackClient::flushPendingSessions() { /* queued via SingleShotConnection */ }

QString PlaybackClient::playlistUrl(const QString &sessionId) const
{
    return m_proxy->localBase() + "/review/sessions/" + sessionId + "/playlist.m3u8";
}

QString PlaybackClient::mosaicPlaylistUrl(const QString &sessionId) const
{
    return m_proxy->localBase() + "/review/mosaic-sessions/" + sessionId + "/playlist.m3u8";
}

void PlaybackClient::createExport(const QString &cameraId, const QString &wallStartIso,
                                  const QString &wallEndIso, const QString &mode,
                                  const QString &destPath, const QString &groupId,
                                  const QString &purpose, bool hevcCapable,
                                  const QVariantMap &post)
{
    m_lastExport = { cameraId, wallStartIso, wallEndIso, mode, destPath, groupId, purpose, post, true };
    QNetworkRequest req{QUrl(m_baseUrl + "/review/exports")};
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    QJsonObject body{{"camera_id", cameraId}, {"wall_start", wallStartIso},
                     {"wall_end", wallEndIso}, {"mode", mode}, {"hevc_capable", hevcCapable}};
    if (!groupId.isEmpty()) body.insert("group_id", groupId);
    if (!purpose.isEmpty()) body.insert("purpose", purpose);
    QNetworkReply *reply = m_nam->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, destPath, post]() {
        finishExportRequest(reply, destPath, post);
    });
}

void PlaybackClient::retryLastExportAsHigh()
{
    if (!m_lastExport.valid)
        return;
    const LastExport e = m_lastExport;   // copy — createExport overwrites m_lastExport
    createExport(e.cameraId, e.wallStart, e.wallEnd, e.mode, e.destPath, e.groupId, e.purpose,
                 /*hevcCapable=*/true, e.post);
}

void PlaybackClient::createMosaicExport(const QString &sessionId, const QString &wallStartIso,
                                        const QString &wallEndIso, const QString &mode,
                                        const QString &destPath, const QString &groupId,
                                        const QString &purpose)
{
    QNetworkRequest req{QUrl(m_baseUrl + "/review/mosaic-sessions/" + sessionId + "/exports")};
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    QJsonObject body{{"wall_start", wallStartIso}, {"wall_end", wallEndIso}, {"mode", mode}};
    if (!groupId.isEmpty()) body.insert("group_id", groupId);
    if (!purpose.isEmpty()) body.insert("purpose", purpose);
    QNetworkReply *reply = m_nam->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, destPath]() {
        finishExportRequest(reply, destPath, {});
    });
}

void PlaybackClient::finishExportRequest(QNetworkReply *reply, const QString &destPath,
                                         const QVariantMap &post)
{
    reply->deleteLater();
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const auto networkError = reply->error();
    const bool accepted = status >= 200 && status < 300;
    const auto body = QJsonDocument::fromJson(reply->readAll()).object();
    const QString jobId = body.value("job_id").toString();
    if (accepted && networkError == QNetworkReply::NoError && !jobId.trimmed().isEmpty()) {
        m_exportDest.insert(jobId, destPath);
        if (!post.isEmpty()) m_exportPost.insert(jobId, post);   // client compression/overlays
        emit exportStarted(jobId);
        setExportState(QStringLiteral("preparing"), -1, tr("Queued on the server"));
        QTimer::singleShot(1500, this, [this, jobId]() { pollExport(jobId); });
        return;
    }

    qWarning("[EXPORT] create failed http_status=%d network_error=%d", status, int(networkError));
    if (status == 401)
        AuthController::instance()->noteUnauthorized();

    QString detail;
    if (status == 0 || (accepted && networkError != QNetworkReply::NoError)) {
        detail = tr("The server did not return a complete response to the export request.");
    } else if (accepted) {
        detail = tr("The server accepted the export request but returned no export job ID.");
    } else if (status == 403 && body.value("code").toString() == QLatin1String("role_not_authorized")) {
        detail = tr("Sign in as an Operator or Administrator to export clips.");
    } else {
        detail = wt::localisedServerError(body);
        if (detail.isEmpty())
            detail = tr("The server rejected the export request (HTTP %1).").arg(status);
    }
    emit exportFailed(QString(), detail);
}

void PlaybackClient::fetchExports()
{
    if (!m_loggedIn) {
        if (!AuthController::instance()->authenticated()) { emit exportsListReady({}); return; }
        ensureReady();
        connect(this, &PlaybackClient::camerasResolved, this,
                [this]() { fetchExports(); }, Qt::SingleShotConnection);
        return;
    }
    QNetworkReply *reply = m_nam->get(QNetworkRequest{QUrl(m_baseUrl + "/review/exports?limit=200")});
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (code != 200) { emit exportsListReady({}); return; }   // endpoint absent / error → empty (honest)
        const auto obj = QJsonDocument::fromJson(reply->readAll()).object();
        QVariantList out;
        for (const auto &v : obj.value("exports").toArray()) {
            QVariantMap m = v.toObject().toVariantMap();
            // Route the token download through the local proxy (same as pollExport's
            // download), so "Open" works with the session.
            QString dl = m.value("download_url").toString();
            if (!dl.isEmpty()) {
                dl.replace("/api/review/", "/review/");
                m["downloadUrl"] = m_proxy->localBase() + dl;
            } else {
                m["downloadUrl"] = QString();
            }
            out.append(m);
        }
        emit exportsListReady(out);
    });
}

void PlaybackClient::pollExport(const QString &jobId)
{
    QNetworkReply *reply = m_nam->get(QNetworkRequest{QUrl(m_baseUrl + "/review/exports/" + jobId)});
    connect(reply, &QNetworkReply::finished, this, [this, reply, jobId]() {
        reply->deleteLater();
        const auto obj = QJsonDocument::fromJson(reply->readAll()).object();
        const QString state = obj.value("state").toString();
        emit exportProgress(jobId, state);
        // NO progress field exists on this job object (checked against a real one,
        // 2026-09-22), so the fraction stays -1 and the bar stays indeterminate. What
        // IS real: started_at tells us the server picked the job up rather than merely
        // queueing it, and this line re-fires every 2 s, so the detail text changing is
        // itself evidence the pipeline is alive.
        if (state != "ready" && state != "failed" && state != "error") {
            const bool picked = !obj.value("started_at").isNull()
                                && !obj.value("started_at").toString().isEmpty();
            setExportState(QStringLiteral("preparing"), -1,
                           picked ? tr("Building the clip on the server")
                                  : tr("Queued on the server"));
        }
        if (state == "ready") {
            // CV now returns an ABSOLUTE download URL. Verified against a live job
            // 2026-09-23: "http://<host>:8000/review/exports/<id>/download?token=...".
            // This line used to receive a PATH (under /api/review/) and prepend the
            // local proxy base to it. Given an absolute URL that concatenation built
            // "http://127.0.0.1:<port>" + "http://100.107.51.72:8000/review/..." which
            // QUrl parses to a host of "", so every download died with "Host  not
            // found" — the server built the clip and the client could never fetch it.
            // Take the path+query in both shapes, so the proxy route is exactly what it
            // always was and a contract change back would not break it again.
            const QString rawDl = obj.value("download_url").toString();
            const QUrl dlUrl(rawDl);
            QString dl = dlUrl.isRelative()
                       ? rawDl
                       : dlUrl.path() + (dlUrl.hasQuery() ? QStringLiteral("?") + dlUrl.query()
                                                          : QString());
            dl.replace("/api/review/", "/review/");
            // DIRECT TO THE API, NOT THROUGH HlsProxy. The proxy writes its loopback
            // socket only from the upstream reply's finished handler (its own note at
            // HlsProxy.cpp:115-127), so it buffers the WHOLE response before a byte
            // moves. Measured 2026-09-23 on a 1 h export: downloadProgress sat at
            // "Starting download" for 286 s and then reported 647 MB in 2.4 s - the
            // local hand-off, not the transfer. The progress strip was therefore
            // motionless for exactly the wait it exists to explain, and 647 MB sat in
            // the proxy's memory first.
            //
            // The proxy was only ever needed to attach the session cookie, and an
            // export download does not need it: the URL carries its own ?token=. Host
            // comes from m_baseUrl rather than the one CV advertises, so the transfer
            // uses the address we already know is reachable.
            downloadExport(jobId, m_baseUrl + dl, m_exportDest.value(jobId));
        } else if (state == "failed" || state == "error") {
            setExportState(QString(), -1, QString());
            emit exportFailed(jobId, obj.value("error_msg").toString());
        } else {
            QTimer::singleShot(2000, this, [this, jobId]() { pollExport(jobId); });
        }
    });
}

void PlaybackClient::downloadExport(const QString &jobId, const QString &url,
                                    const QString &destPath)
{
    if (destPath.isEmpty()) {
        emit exportFailed(jobId, "No export destination set.");
        return;
    }
    auto *file = new QFile(destPath);
    if (!file->open(QIODevice::WriteOnly)) {
        file->deleteLater();
        emit exportFailed(jobId, "Cannot write to " + destPath);
        return;
    }
    QNetworkRequest req{QUrl(url)};
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    QNetworkReply *reply = m_nam->get(req);
    // Stream chunks straight to disk so a large clip never sits in memory.
    connect(reply, &QNetworkReply::readyRead, file, [reply, file]() { file->write(reply->readAll()); });
    // The one phase with a genuine denominator. If the server sends no Content-Length,
    // total is -1 and we say so by staying indeterminate while still showing the bytes
    // that HAVE arrived - a number that moves is what tells the operator we are alive.
    setExportState(QStringLiteral("downloading"), -1, tr("Starting download"));
    connect(reply, &QNetworkReply::downloadProgress, this, [this](qint64 got, qint64 total) {
        const qreal frac = total > 0 ? qBound<qreal>(0.0, qreal(got) / qreal(total), 1.0) : -1;
        setExportState(QStringLiteral("downloading"), frac,
                       total > 0 ? tr("%1 of %2").arg(humanBytes(got), humanBytes(total))
                                 : tr("%1 downloaded").arg(humanBytes(got)));
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, file, jobId, destPath]() {
        reply->deleteLater();
        file->write(reply->readAll());
        file->flush();
        const qint64 sz = file->size();
        file->close();
        file->deleteLater();
        m_exportDest.remove(jobId);
        if (reply->error() == QNetworkReply::NoError && sz > 0) {
            // Client-side post-processing (compression ladder / overlay burn-in): the
            // downloaded clip becomes the transcode source; the final lands back at
            // destPath. cilex-vision's export is clean footage (no overlays) — exactly
            // the source we want.
            if (m_exportPost.contains(jobId)) {
                const QVariantMap post = m_exportPost.take(jobId);
                const QString srcTmp = destPath + QStringLiteral(".src.mp4");
                QFile::remove(srcTmp);
                if (QFile::rename(destPath, srcTmp)) {
                    emit exportProgress(jobId, QStringLiteral("compressing"));
                    setExportState(QStringLiteral("compressing"), -1, tr("Starting"));
                    runPostProcess(jobId, srcTmp, destPath, post);
                    return;
                }
                // couldn't stage the source → fall through, deliver the original as-is
            }
            setExportState(QString(), -1, QString());
            m_lastExportBytes = sz;                  // exact, straight off the file
            emit exportSaved(jobId, destPath);
        } else {
            setExportState(QString(), -1, QString());
            QFile::remove(destPath);   // don't leave a partial/empty file behind
            emit exportFailed(jobId, reply->error() == QNetworkReply::NoError
                                         ? QStringLiteral("Downloaded clip was empty.")
                                         : reply->errorString());
        }
    });
}

void PlaybackClient::runPostProcess(const QString &jobId, const QString &srcPath,
                                    const QString &dstPath, const QVariantMap &post)
{
    auto *tc = new ClipTranscoder(this);
    connect(tc, &ClipTranscoder::progress, this, [this, jobId](int pct) {
        emit exportProgress(jobId, QStringLiteral("compressing %1%").arg(pct));
        // ffmpeg's own `time=` against the clip duration - best-effort but MEASURED,
        // so it is allowed a real fill. It was already computed here and thrown away
        // into a string nothing in QML listened to.
        setExportState(QStringLiteral("compressing"), qBound(0.0, pct / 100.0, 1.0),
                       tr("Re-encoding on this machine"));
    });
    connect(tc, &ClipTranscoder::finished, this, [this, jobId, srcPath, tc](const QString &out) {
        QFile::remove(srcPath);
        tc->deleteLater();
        setExportState(QString(), -1, QString());
        m_lastExportBytes = QFileInfo(out).size();   // the re-encode changed it
        emit exportSaved(jobId, out);
    });
    connect(tc, &ClipTranscoder::failed, this, [this, jobId, srcPath, dstPath, tc](const QString &err) {
        // Keep the operator's footage: restore the un-transcoded original at dstPath,
        // and report the compression failure honestly.
        QFile::remove(dstPath);
        QFile::rename(srcPath, dstPath);
        tc->deleteLater();
        setExportState(QString(), -1, QString());
        emit exportFailed(jobId, QStringLiteral("Couldn't compress the clip (%1) — kept the original-quality export.").arg(err));
    });
    tc->start(srcPath, dstPath, post.value(QStringLiteral("height")).toInt(),
              post.value(QStringLiteral("name")).toBool(),
              post.value(QStringLiteral("timestamp")).toBool(),
              post.value(QStringLiteral("label")).toString(),
              post.value(QStringLiteral("startEpochMs")).toLongLong(),
              post.value(QStringLiteral("durationMs")).toLongLong());
}

QImage ThumbTileProvider::requestImage(const QString &id, QSize *size, const QSize &requested)
{
    QImage img = PlaybackClient::thumbTile(id);
    if (img.isNull()) {
        static const bool trace = qEnvironmentVariableIsSet("WT_TRACE");
        if (trace)
            qInfo().noquote() << QStringLiteral("[THUMBTILE] MISS id=%1").arg(id);
        img = QImage(16, 9, QImage::Format_RGB32);
        img.fill(QColor(0x16, 0x14, 0x0f));
    }
    if (requested.isValid() && requested.width() > 0)
        img = img.scaled(requested, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    if (size)
        *size = img.size();
    return img;
}
