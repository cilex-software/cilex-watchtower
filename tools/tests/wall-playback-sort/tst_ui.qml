import QtQuick
import QtQuick.Layouts
import QtTest
import Watchtower

Rectangle {
    id: screen
    width: 1440
    height: 900
    color: Theme.bg
    FontLoader { source: "../../../assets/fonts/SpaceGrotesk-Variable.ttf" }
    FontLoader { source: "../../../assets/fonts/JetBrainsMono-Regular.ttf" }

    QtObject {
        id: roster
        property var cameras: []
        property int total: cameras.length
        property int onlineCount: 24
        property int offlineCount: 6
        property int notRecordingCount: 3
        property int archiveDelayedCount: 0
        property int recordingHealthUnknownCount: 0
        property bool playbackEnabled: true
        signal groupsChanged()
        signal functionsChanged()

        function ipKey(ip) {
            var p = String(ip || "").split(".");
            if (p.length !== 4) return 999999999;
            return ((+p[0]) * 16777216) + ((+p[1]) * 65536) + ((+p[2]) * 256) + (+p[3]);
        }
        function liveRank(cam) {
            return cam.live === CameraStatus.Live ? 0
                 : cam.live === CameraStatus.Degraded ? 1
                 : cam.live === CameraStatus.Offline ? 3 : 2;
        }
        function statusRank(cam) {
            if (cam.live === CameraStatus.Offline) return 0;
            if (cam.recording === CameraStatus.NotRecording) return 1;
            if (cam.live === CameraStatus.Degraded) return 2;
            if (cam.recording === CameraStatus.RecordingGap) return 3;
            return 4;
        }
        function get(i) { return (i >= 0 && i < cameras.length) ? cameras[i] : null; }
        function cameraByBackendId(id) {
            for (var i = 0; i < cameras.length; ++i)
                if (cameras[i].camId === id) return cameras[i];
            return null;
        }
        function groupList() {
            var street = 0, inside = 0;
            for (var i = 0; i < cameras.length; ++i) {
                if (cameras[i].groupId === "street") ++street;
                else if (cameras[i].groupId === "inside") ++inside;
            }
            return [
                { id: "street", name: "Street", total: street },
                { id: "inside", name: "Inside", total: inside },
                { id: "empty",  name: "Empty",  total: 0 }
            ];
        }
        function page(group, filter, sort, number, size) {
            var rows = cameras.filter(function(cam) {
                return group === "" || cam.groupId === group;
            }).slice();
            if (sort === "alpha") {
                rows.sort(function(a, b) { return a.name.localeCompare(b.name); });
            } else if (sort === "ip") {
                rows.sort(function(a, b) {
                    var ka = ipKey(a.ip), kb = ipKey(b.ip);
                    return ka !== kb ? ka - kb : a.name.localeCompare(b.name);
                });
            } else if (sort === "live") {
                rows.sort(function(a, b) {
                    var ra = liveRank(a), rb = liveRank(b);
                    if (ra !== rb) return ra - rb;
                    var ka = ipKey(a.ip), kb = ipKey(b.ip);
                    return ka !== kb ? ka - kb : a.name.localeCompare(b.name);
                });
            } else if (sort === "status") {
                rows.sort(function(a, b) {
                    var sa = statusRank(a), sb = statusRank(b);
                    return sa !== sb ? sa - sb : a.name.localeCompare(b.name);
                });
            }
            // "default" preserves stream order (cameras array order).
            return rows.slice((number - 1) * size, number * size);
        }
        function refresh() {}
    }

    QtObject {
        id: clientStub
        property int openCalls: 0
        property var lastIds: []
        signal mosaicSessionReady(string sid, var g, var c, double dur, var fragments, var meta)
        signal mosaicSessionFailed(string err, bool pending)
        signal coverageUnionReady(bool available, int retDays, var unionDays)
        signal timelineReady(string cid, string mode, var blocks)

        function reset() { openCalls = 0; lastIds = []; }
        function cameraIdForIp(ip) {
            for (var i = 0; i < roster.cameras.length; ++i)
                if (roster.cameras[i].ip === ip) return roster.cameras[i].camId;
            return "";
        }
        function cameraIdForMac(mac) { return ""; }
        function ensureReady() {}
        function openMosaicSession(ids, startIso, endIso, cols, rows, replaces, prewarmAt) {
            ++openCalls;
            lastIds = ids.slice();
        }
        function disposeMosaicSession(sid) {}
        function fetchCoverageUnion(ids) {}
        function fetchTimeline(cid, s, e, bins) {}
        function prewarmMosaic(sid, fi, ahead) {}
        function mosaicPlaylistUrl(sid) { return ""; }
    }

    Component {
        id: harnessComponent
        ColumnLayout {
            anchors.fill: parent
            spacing: 0
            property alias topBar: bar
            property alias wall: wp
            property bool resetSignalFired: false

            TopBar {
                id: bar
                Layout.fillWidth: true
                playbackWall: wp.visible
                wallGroupOptions: wp.groupOpts
                wallGroupCurrentId: wp.wallGroupLabel !== "" ? wp.wallGroupId : "__custom__"
                wallGroupLabel: wp.wallGroupLabel !== "" ? wp.wallGroupLabel : qsTr("Custom selection")
                wallSortMode: wp.sortMode
                onWallGroupPicked: (id, name) => wp.loadGroup(id, name)
                onWallSortPicked: (mode) => wp.selectSort(mode)
                cameraModel: roster
                initials: "OP"
                operatorName: "Operator"
                hasAlerts: false
            }

            WallPlayback {
                id: wp
                Layout.fillWidth: true
                Layout.fillHeight: true
                visible: true
                client: clientStub
                cameraModel: roster
                onResetToLiveRequested: parent.resetSignalFired = true
            }
        }
    }

    TestCase {
        id: test
        name: "WallPlaybackSortUi"
        when: windowShown
        property var harness: null

        function buildRoster() {
            // 30 cameras constructed so default, alpha, ip, live, and status each produce
            // distinct orderings across both a 16-camera custom slice and a 22-camera group.
            var names = [
                "Zeta Gate", "Alpha North", "Mu Courtyard", "Delta Dock", "Omega Roof",
                "Beta Lobby", "Sigma Hall", "Kappa West", "Epsilon Yard", "Theta Ramp",
                "Lambda Vault", "Iota Fence", "Gamma Alley", "Nu Garage", "Xi Annex",
                "Omicron Pier", "Pi Tower", "Rho Bridge", "Tau Depot", "Upsilon Plaza",
                "Phi Atrium", "Chi Stair", "Psi Loading", "Eta Garden", "Vega Corner",
                "Orion Entry", "Lyra Path", "Cygnus Bay", "Draco Wall", "Nova Arch"
            ];
            var octets = [
                145, 102, 188, 117, 199, 104, 176, 131, 163, 109,
                192, 121, 154, 108, 181, 136, 169, 112, 195, 127,
                158, 106, 184, 141, 173, 115, 190, 124, 160, 101
            ];
            var out = [];
            for (var i = 0; i < 30; ++i) {
                var num = (i < 9 ? "0" : "") + (i + 1);
                var live = (i % 5 === 0) ? CameraStatus.Offline
                         : (i % 5 === 2) ? CameraStatus.Degraded
                         : CameraStatus.Live;
                var rec = (i % 7 === 1) ? CameraStatus.NotRecording
                        : (i % 7 === 3) ? CameraStatus.RecordingGap
                        : CameraStatus.Recording;
                out.push({
                    camId: "cam-" + num,
                    name: names[i],
                    ip: "192.168.1." + octets[i],
                    mac: "00:11:22:33:44:" + num,
                    groupId: i < 22 ? "street" : "inside",
                    groupName: i < 22 ? "Street" : "Inside",
                    live: live,
                    recording: rec,
                    recordingMode: "motion"
                });
            }
            return out;
        }

        function camIdsOf(list) {
            var out = [];
            for (var i = 0; i < list.length; ++i) out.push(list[i].camId);
            return out;
        }

        function init() {
            Settings.reset();
            clientStub.reset();
            roster.cameras = buildRoster();
            harness = harnessComponent.createObject(screen);
            verify(harness !== null, "harness created");
            // Seed with the first 16 cameras in default order, mimicking enterWallPlayback().
            harness.wall.seedCameras(roster.cameras.slice(0, 16), "live");
            harness.wall.openFor(60);
            wait(50);
        }

        function cleanup() {
            if (harness) {
                harness.destroy();
                harness = null;
            }
            wait(0);
        }

        function test_topBarSortVisibilityAndAllFiveModes() {
            var switcher = findChild(harness.topBar, "wallSortSwitcher");
            verify(switcher !== null, "wallSortSwitcher exists in TopBar");
            verify(switcher.visible && switcher.width > 0 && switcher.height > 0, "wallSortSwitcher visible on playback wall");

            // Hide playback wall -> sort switcher hides on the normal TopBar.
            harness.wall.visible = false;
            wait(20);
            verify(!switcher.visible, "wallSortSwitcher hides when playback wall is not shown");
            harness.wall.visible = true;
            wait(20);
            verify(switcher.visible, "wallSortSwitcher returns when playback wall is shown");

            // Open the sort menu and verify all five Live-wall sort options + translations.
            var btn = findChild(switcher, "sortSwitcherButton");
            verify(btn !== null);
            mouseClick(btn);
            wait(40);
            verify(switcher.popupOpen, "sort popup opened");

            var isRu = Qt.application.arguments.join(" ").indexOf("watchtower_ru.qm") >= 0;
            var expected = isRu ? {
                "prefix":  "Сортировка: ",
                "live":    "Сначала в эфире",
                "ip":      "IP-адрес",
                "default": "Порядок потоков",
                "status":  "Сначала по статусу",
                "alpha":   "По алфавиту"
            } : {
                "prefix":  "Sort: ",
                "live":    "Live first",
                "ip":      "IP address",
                "default": "Stream order",
                "status":  "Status first",
                "alpha":   "Alphabetical"
            };

            var closedLabel = findChild(switcher, "sortSwitcherLabel");
            verify(closedLabel !== null);
            compare(closedLabel.text, expected.prefix + expected.live);

            var modes = ["live", "ip", "default", "status", "alpha"];
            for (var i = 0; i < modes.length; ++i) {
                var m = modes[i];
                var optLbl = findChild(switcher.popupContent, "sortOptionLabel_" + m);
                verify(optLbl !== null, "option label exists for " + m);
                compare(optLbl.text, expected[m], "translated option text for " + m);
            }

            var shotPath = isRu ? "/tmp/watchtower-wall-sort-ru.png" : "/tmp/watchtower-wall-sort-en.png";
            var img = grabImage(screen);
            compare(img.width, screen.width);
            compare(img.height, screen.height);
            img.save(shotPath);
            switcher.close();
            wait(20);
        }

        function test_customSelectionSortsAllFiveModesWithoutRedundantReopen() {
            var seededIds = camIdsOf(harness.wall.cameras).slice().sort();
            compare(seededIds.length, 16);
            var switcher = findChild(harness.topBar, "wallSortSwitcher");
            var btn = findChild(switcher, "sortSwitcherButton");

            var modes = ["ip", "alpha", "status", "default", "live"];
            for (var i = 0; i < modes.length; ++i) {
                var m = modes[i];
                var opensBefore = clientStub.openCalls;
                mouseClick(btn);
                wait(20);
                var row = findChild(switcher.popupContent, "sortOption_" + m);
                verify(row !== null, "clickable row for " + m);
                mouseClick(row);
                wait(20);

                compare(harness.wall.sortMode, m, "wall sortMode updated to " + m);
                compare(Settings.wallSort(), m, "Settings persisted wallSort " + m);
                compare(camIdsOf(harness.wall.cameras).slice().sort(), seededIds,
                        "custom 16-camera membership preserved under " + m);

                var expectedOrder = camIdsOf(roster.page("", "", m, 1, 30)).filter(function(id) {
                    return seededIds.indexOf(id) >= 0;
                });
                compare(camIdsOf(harness.wall.cameras), expectedOrder,
                        "wall cameras ordered by " + m);
                compare(Settings.wallLayout(), expectedOrder,
                        "persisted wall layout matches " + m + " order");
                compare(clientStub.openCalls, opensBefore + 1,
                        "re-composited once when order changed to " + m);
                compare(clientStub.lastIds, expectedOrder,
                        "mosaic session opened with " + m + " ordered camera IDs");

                // Re-selecting the active sort mode must not re-composite an unchanged grid.
                mouseClick(btn);
                wait(20);
                mouseClick(findChild(switcher.popupContent, "sortOption_" + m));
                wait(20);
                compare(clientStub.openCalls, opensBefore + 1,
                        "no redundant re-composite when " + m + " order is already on screen");
            }
        }

        function test_groupScopedWallLoadsAndSortsTop16() {
            harness.wall.selectSort("alpha");
            harness.topBar.wallGroupPicked("street", "Street");
            wait(20);
            compare(harness.wall.wallGroupId, "street");
            compare(harness.wall.wallGroupLabel, "Street");
            compare(camIdsOf(harness.wall.cameras), camIdsOf(roster.page("street", "", "alpha", 1, 16)),
                    "group load uses active alpha sort");

            var modes = ["ip", "status", "live", "default", "alpha"];
            for (var i = 0; i < modes.length; ++i) {
                var m = modes[i];
                harness.topBar.wallSortPicked(m);
                wait(20);
                compare(camIdsOf(harness.wall.cameras), camIdsOf(roster.page("street", "", m, 1, 16)),
                        "Street group top-16 follows " + m + " sort");
            }

            // Switch to All cameras ("") and verify top-16 across all 30 cameras.
            harness.topBar.wallGroupPicked("", "All cameras");
            wait(20);
            compare(harness.wall.wallGroupId, "");
            compare(camIdsOf(harness.wall.cameras), camIdsOf(roster.page("", "", "alpha", 1, 16)));
            harness.topBar.wallSortPicked("ip");
            wait(20);
            compare(camIdsOf(harness.wall.cameras), camIdsOf(roster.page("", "", "ip", 1, 16)));
        }

        function test_pickersAndUseLiveWallFollowSort() {
            var modes = ["alpha", "ip", "status", "live", "default"];
            for (var i = 0; i < modes.length; ++i) {
                var m = modes[i];
                harness.wall.selectSort(m);
                var fullExpected = camIdsOf(roster.page("", "", m, 1, 30));
                compare(camIdsOf(harness.wall.pickerRows), fullExpected,
                        "EDIT CAMERAS picker rows follow " + m);
                compare(camIdsOf(harness.wall.cellPickerRows), fullExpected,
                        "per-cell replacement picker rows follow " + m);
            }

            // Apply a hand-picked 4-camera set while sortMode is "ip" -> lands in IP order.
            harness.wall.selectSort("ip");
            harness.wall.pickIds = ({ "cam-01": true, "cam-30": true, "cam-02": true, "cam-05": true });
            harness.wall.pickerOpen = true;
            harness.wall.applyPick();
            compare(camIdsOf(harness.wall.cameras), ["cam-30", "cam-02", "cam-01", "cam-05"],
                    "applyPick orders chosen cameras by active sortMode (ip: .101, .102, .145, .199)");

            // Clear back to live wall via Settings + reset signal.
            Settings.clearWallLayout();
            Settings.clearWallSort();
            compare(Settings.wallLayout(), []);
            compare(Settings.wallSort(), "");
        }
    }
}
