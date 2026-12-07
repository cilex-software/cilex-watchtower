#!/usr/bin/env python3
"""Pin Watchtower event-frame recovery invariants against regressions.

Verifies:
1. EventModel::refreshIncremental() updates known rows when episode completion
   fields (durationMs, recordingId, clipUrl, eventState) arrive — preventing
   active continuous-camera events from staying frozen at durationSec=0.
2. EventModel::fetchLiveFeed() includes durationMs/recordingId/eventState in
   the live-feed signature so OpsSidebar updates when active events finish.
3. EvSnapshot.qml, OpsSidebar.qml, and SingleCameraDetail.qml do not skip
   active or fresh (< 180s) events when recordingId is null (continuous cameras),
   and EvSnapshot.qml retries transient 503 ("too_young"/governor) stills.
"""
from __future__ import annotations

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def main() -> int:
    em = read("src/models/EventModel.cpp")
    m_inc = re.search(r"void EventModel::refreshIncremental\(\)\s*\{.*?\n\}", em, re.S)
    assert m_inc, "refreshIncremental() not found"
    inc = m_inc.group(0)
    for field in ("durationMs", "recordingId", "clipUrl", "eventState"):
        assert f"cur.{field} != e.{field}" in inc, f"refreshIncremental missing {field} patch check"
    print("PASS  refreshIncremental() patches durationMs/recordingId/clipUrl/eventState")

    m_feed = re.search(r"void EventModel::fetchLiveFeed\(\)\s*\{.*?\n\}", em, re.S)
    assert m_feed, "fetchLiveFeed() not found"
    feed = m_feed.group(0)
    assert "QString::number(durMs)" in feed and "recId" in feed and "evState" in feed, (
        "fetchLiveFeed() sig must include durationMs, recordingId, and eventState"
    )
    print("PASS  fetchLiveFeed() signature tracks episode completion")

    snap = read("qml/EvSnapshot.qml")
    assert "_isActiveOrFresh" in snap and "!root._isActiveOrFresh" in snap, (
        "EvSnapshot._noEpisode must allow active or fresh events on continuous cameras"
    )
    assert "stillRetry" in snap and "_stillTry" in snap and "?_t=" in snap, (
        "EvSnapshot must retry transient 503 event stills with cache-busting query"
    )
    assert "_stillRetrying" in snap and "loading event frame" in snap, (
        "EvSnapshot must distinguish retrying fresh stills from unavailable stills"
    )
    print("PASS  EvSnapshot.qml requests active/fresh stills and retries transient 503s")

    ops = read("qml/OpsSidebar.qml")
    assert "isActiveOrFresh" in ops and "!isActiveOrFresh" in ops, (
        "OpsSidebar must allow active or fresh events"
    )
    print("PASS  OpsSidebar.qml requests active/fresh stills")

    scd = read("qml/SingleCameraDetail.qml")
    assert "evStillRetry" in scd and 'eventState === "active"' in scd, (
        "SingleCameraDetail must allow active/fresh events and retry transient 503s"
    )
    print("PASS  SingleCameraDetail.qml requests active/fresh stills and retries 503s")

    print("all passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
