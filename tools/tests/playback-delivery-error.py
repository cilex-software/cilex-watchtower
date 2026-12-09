#!/usr/bin/env python3
"""Pin Watchtower playback delivery-failure handling against regressions.

Verifies:
1. HlsProxy emits playbackDeliveryFailed on single-camera /review/sessions/
   playlist failures, auth failures, and consecutive terminal segment failures
   while excluding mosaic sessions and 410 gaps, and uses standard HTTP reason
   phrases on non-200 responses.
2. PlaybackClient forwards HlsProxy::playbackDeliveryFailed to QML as
   streamError(sessionId, httpCode, error).
3. PlaybackScreen handles client.onStreamError, player.onErrorOccurred, and
   InvalidMedia/EndOfMedia-without-first-frame, stopping the loading spinner
   and rendering root.errorText in the honest ERROR banner with Retry.
4. EvHeroPlayer handles client.onStreamError and player.onErrorOccurred.
"""
from __future__ import annotations

import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def main() -> int:
    hp_h = read("src/models/HlsProxy.h")
    hp_cpp = read("src/models/HlsProxy.cpp")
    assert "void playbackDeliveryFailed(" in hp_h, "HlsProxy missing playbackDeliveryFailed signal"
    assert "reviewSessionId(" in hp_cpp and "httpReasonPhrase(" in hp_cpp, (
        "HlsProxy missing reviewSessionId or httpReasonPhrase"
    )
    assert "code == 410" in hp_cpp and "kConsecutiveSegFailureLimit" in hp_cpp, (
        "HlsProxy must ignore 410 gaps and require consecutive segment failures"
    )
    assert "if (isSegmentPath(path))" in hp_cpp and "recordPlaylistSegCount(" in hp_cpp, (
        "HlsProxy must scope 200 reset to segments only and track single-segment playlists"
    )
    assert "!m_sessionFaulted.contains(sid)" in hp_cpp and "cancelPrefetchesForSession(" in hp_cpp, (
        "HlsProxy must deduplicate playbackDeliveryFailed per session and cancel session prefetches"
    )
    print("PASS  HlsProxy detects single-camera playlist/segment delivery failures")

    pc_h = read("src/models/PlaybackClient.h")
    pc_cpp = read("src/models/PlaybackClient.cpp")
    assert "void streamError(const QString &sessionId, int httpCode, const QString &error);" in pc_h, (
        "PlaybackClient missing streamError signal"
    )
    assert "&HlsProxy::playbackDeliveryFailed" in pc_cpp and "emit streamError(" in pc_cpp, (
        "PlaybackClient not forwarding HlsProxy::playbackDeliveryFailed"
    )
    print("PASS  PlaybackClient forwards HlsProxy delivery failures as streamError")

    ps = read("qml/PlaybackScreen.qml")
    assert "function onStreamError(" in ps, "PlaybackScreen missing onStreamError handler"
    assert "function _failStream(" in ps, "PlaybackScreen missing shared _failStream teardown helper"
    assert "onErrorOccurred:" in ps, "PlaybackScreen MediaPlayer missing onErrorOccurred handler"
    assert "MediaPlayer.InvalidMedia" in ps and "MediaPlayer.EndOfMedia && root._ttffPending" in ps, (
        "PlaybackScreen must stop spinning on InvalidMedia or EndOfMedia without first frame"
    )
    assert "root._streamError" in ps and "root.errorText !== \"\"" in ps, (
        "PlaybackScreen ERROR banner must surface root.errorText on stream failure"
    )
    assert "harvester.abortOnError()" in ps, (
        "PlaybackScreen must abort pre-armed FrameHarvester on terminal stream error"
    )
    assert "root._boundedWindow" in ps and 'sessionId = "";' in ps, (
        "PlaybackScreen must preserve bounded window on Retry and clear stale sessionId"
    )
    fh = read("qml/FrameHarvester.qml")
    assert "function abortOnError()" in fh, "FrameHarvester missing abortOnError()"
    print("PASS  PlaybackScreen surfaces segment/media errors instead of spinning forever")

    hero = read("qml/EvHeroPlayer.qml")
    assert "function onStreamError(" in hero, "EvHeroPlayer missing onStreamError handler"
    assert "function _failStream(" in hero, "EvHeroPlayer missing shared _failStream helper"
    assert "hp._failStream(errorString !== \"\"" in hero, "EvHeroPlayer must surface MediaPlayer errors"
    assert "MediaPlayer.InvalidMedia" in hero and "MediaPlayer.EndOfMedia && !hp._lit" in hero, (
        "EvHeroPlayer must surface InvalidMedia/EndOfMedia without rendered frame"
    )
    print("PASS  EvHeroPlayer surfaces segment/media errors")

    print("all passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
