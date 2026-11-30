#!/usr/bin/env bash
set -euo pipefail
repo="$(cd "$(dirname "$0")/../../.." && pwd)"
if [[ -n "${QT_BIN:-}" ]]; then
    runner="$QT_BIN/qmltestrunner"
    lrelease_bin="$QT_BIN/lrelease"
else
    runner="$(command -v qmltestrunner)"
    lrelease_bin="$(command -v lrelease)"
fi

fixture_import="$(mktemp -d /tmp/watchtower-wall-sort-qml.XXXXXX)"
trap 'rm -rf -- "$fixture_import"' EXIT
mkdir "$fixture_import/Watchtower"

for component in TopBar WallPlayback GroupSwitcher SortSwitcher StatusSummaryChip WatchChip AlertsDropdown Icon IconButton LoadingState PlaybackCalendar WpCell Theme EventStyle; do
    cp "$repo/qml/$component.qml" "$fixture_import/Watchtower/"
done
cp "$repo/qml/WatchNames.js" "$fixture_import/Watchtower/"
cp "$repo/tools/tests/live-arrangement/fixtures/CameraStatus.qml" "$fixture_import/Watchtower/"

cat > "$fixture_import/Watchtower/Settings.qml" <<'EOF'
pragma Singleton
import QtQml

QtObject {
    property bool time24h: true
    property int wallScrubH: 160
    property bool eventsOnScrubber: true
    property var _wallIds: []
    property string _wallSort: ""
    function reset() { _wallIds = []; _wallSort = ""; }
    function clock(ms, seconds) {
        return Qt.formatTime(new Date(ms), seconds ? "HH:mm:ss" : "HH:mm");
    }
    function wallLayout() { return _wallIds.slice(); }
    function setWallLayout(ids) { _wallIds = ids.slice(); }
    function clearWallLayout() { _wallIds = []; }
    function wallSort() { return _wallSort; }
    function setWallSort(mode) { _wallSort = mode; }
    function clearWallSort() { _wallSort = ""; }
}
EOF

cat > "$fixture_import/Watchtower/Artifacts.qml" <<'EOF'
pragma Singleton
import QtQml

QtObject {
    function newExportPath(base, ext) { return "/tmp/wt-sort-fixture-" + base + "." + (ext || "mp4"); }
}
EOF

cat > "$fixture_import/Watchtower/Watch.qml" <<'EOF'
pragma Singleton
import QtQml

QtObject {
    property bool available: false
    property string stationId: ""
    property var watchstate: ({})
    property bool onWatch: false
    property string startedAt: ""
    property string guardName: ""
    property var roster: []
}
EOF

cat > "$fixture_import/Watchtower/AuthController.qml" <<'EOF'
pragma Singleton
import QtQml

QtObject {
    property string username: "Operator"
    property string role: "admin"
    property string baseUrl: ""
    property bool authenticated: true
    function logout() {}
}
EOF

cat > "$fixture_import/Watchtower/qmldir" <<'EOF'
module Watchtower
singleton Theme 1.0 Theme.qml
singleton EventStyle 1.0 EventStyle.qml
singleton Settings 1.0 Settings.qml
singleton Artifacts 1.0 Artifacts.qml
singleton Watch 1.0 Watch.qml
singleton AuthController 1.0 AuthController.qml
CameraStatus 1.0 CameraStatus.qml
TopBar 1.0 TopBar.qml
WallPlayback 1.0 WallPlayback.qml
GroupSwitcher 1.0 GroupSwitcher.qml
SortSwitcher 1.0 SortSwitcher.qml
StatusSummaryChip 1.0 StatusSummaryChip.qml
WatchChip 1.0 WatchChip.qml
AlertsDropdown 1.0 AlertsDropdown.qml
Icon 1.0 Icon.qml
IconButton 1.0 IconButton.qml
LoadingState 1.0 LoadingState.qml
PlaybackCalendar 1.0 PlaybackCalendar.qml
WpCell 1.0 WpCell.qml
EOF

lang="${WT_TEST_LANG:-en}"
shot="/tmp/watchtower-wall-sort-${lang}.png"
rm -f -- "$shot"

extra_args=("$@")
if [[ "$lang" == "ru" ]]; then
    qm_path="$fixture_import/watchtower_ru.qm"
    "$lrelease_bin" "$repo/i18n/watchtower_ru.ts" -qm "$qm_path" >/dev/null
    extra_args+=("-translation" "$qm_path")
fi

WT_TEST_LANG="$lang" WT_TEST_SHOT="$shot" \
QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software QT_QUICK_CONTROLS_STYLE=Basic \
    "$runner" -input "$repo/tools/tests/wall-playback-sort/tst_ui.qml" -import "$fixture_import" "${extra_args[@]}"

test -s "$shot"
