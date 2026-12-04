// AvoryOS SDDM theme: clock on the left, user carousel on the right, session
// picker in a top bar, power buttons top-right.  Only QtQuick and
// SddmComponents (both shipped by the sddm package for Qt6), so it runs on
// AvoryOS Minimal without Plasma.
import QtQuick 2.15
import SddmComponents 2.0

Rectangle {
    id: root
    width: 1280
    height: 800
    color: "#0d3b5e"

    LayoutMirroring.enabled: Qt.locale().textDirection == Qt.RightToLeft
    LayoutMirroring.childrenInherit: true

    TextConstants { id: textConstants }

    property int sessionIndex: session.index
    property date now: new Date()

    function loginCurrent() {
        var card = users.currentItem
        if (!card)
            return
        status.text = ""
        sddm.login(card.userName, card.password, root.sessionIndex)
    }

    Timer {
        interval: 1000; running: true; repeat: true; triggeredOnStart: true
        onTriggered: root.now = new Date()
    }

    Connections {
        target: sddm
        function onLoginSucceeded() {
            status.text = ""
        }
        function onLoginFailed() {
            status.text = textConstants.loginFailed
            if (users.currentItem) {
                users.currentItem.clearPassword()
            }
        }
        function onInformationMessage(message) {
            status.text = message
        }
    }

    Background {
        anchors.fill: parent
        // Resolve against this theme's folder: a bare relative path would
        // resolve against SddmComponents/, where Background.qml lives.
        source: Qt.resolvedUrl(config.background)
        fillMode: Image.PreserveAspectCrop
        onStatusChanged: {
            if (status == Image.Error && source != Qt.resolvedUrl(config.defaultBackground))
                source = Qt.resolvedUrl(config.defaultBackground)
        }
    }

    // Faint divider between the clock and the user carousel.
    Rectangle {
        x: root.width / 2
        anchors { top: topBar.bottom; bottom: parent.bottom }
        width: 1
        color: "#22ffffff"
    }

    // ---- Clock (left half) -------------------------------------------------
    Column {
        anchors.verticalCenter: parent.verticalCenter
        anchors.horizontalCenter: parent.left
        anchors.horizontalCenterOffset: root.width / 4
        spacing: 2

        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: Qt.formatTime(root.now, "hh:mm")
            color: "white"
            font.pixelSize: Math.max(48, root.height / 9)
            font.weight: Font.Light
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: Qt.formatDate(root.now, "dddd, MMM d")
            color: "#e0ffffff"
            font.pixelSize: Math.max(16, root.height / 36)
        }
    }

    // ---- User carousel (right half) ----------------------------------------
    Item {
        id: carousel
        anchors { left: parent.horizontalCenter; right: parent.right; verticalCenter: parent.verticalCenter }
        height: 240

        Text {
            id: prevArrow
            anchors { left: parent.left; leftMargin: 12; verticalCenter: users.verticalCenter }
            text: "‹"
            color: users.currentIndex > 0 ? "white" : "#40ffffff"
            font.pixelSize: 44
            MouseArea {
                anchors.fill: parent
                anchors.margins: -10
                cursorShape: Qt.PointingHandCursor
                onClicked: users.decrementCurrentIndex()
            }
        }

        Text {
            id: nextArrow
            anchors { right: parent.right; rightMargin: 12; verticalCenter: users.verticalCenter }
            text: "›"
            color: users.currentIndex < users.count - 1 ? "white" : "#40ffffff"
            font.pixelSize: 44
            MouseArea {
                anchors.fill: parent
                anchors.margins: -10
                cursorShape: Qt.PointingHandCursor
                onClicked: users.incrementCurrentIndex()
            }
        }

        ListView {
            id: users
            anchors { left: prevArrow.right; right: nextArrow.left; leftMargin: 12; rightMargin: 12 }
            anchors.verticalCenter: parent.verticalCenter
            height: 230
            clip: true
            focus: true
            orientation: ListView.Horizontal
            spacing: 8
            model: userModel
            currentIndex: userModel.lastIndex
            highlightRangeMode: ListView.StrictlyEnforceRange
            preferredHighlightBegin: (width - 150) / 2
            preferredHighlightEnd: preferredHighlightBegin + 150
            highlightMoveDuration: 200
            boundsBehavior: Flickable.StopAtBounds

            delegate: Item {
                id: card
                width: 150
                height: users.height

                readonly property bool current: ListView.isCurrentItem
                readonly property string userName: model.name
                readonly property bool needsPassword: model.needsPassword === undefined ? true : model.needsPassword
                property alias password: box.password
                function clearPassword() {
                    box.password = ""
                    box.forceActiveFocus()
                }

                PictureBox {
                    id: box
                    anchors.verticalCenter: parent.verticalCenter
                    width: parent.width
                    name: (model.realName === undefined || model.realName === "") ? model.name : model.realName
                    icon: model.icon
                    showPassword: card.needsPassword
                    state: card.current ? "active" : ""
                    focus: card.current
                    opacity: card.current ? 1.0 : 0.75
                    onLogin: root.loginCurrent()
                }

                // Select another user; on the current card without a password,
                // a click logs straight in ("Press to login").
                MouseArea {
                    anchors.fill: box
                    enabled: !card.current || !card.needsPassword
                    cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        if (card.current)
                            root.loginCurrent()
                        else
                            users.currentIndex = index
                    }
                }

                Keys.onPressed: function(event) {
                    if (!card.needsPassword && (event.key === Qt.Key_Return || event.key === Qt.Key_Enter)) {
                        root.loginCurrent()
                        event.accepted = true
                    }
                }
            }

            Keys.onLeftPressed: decrementCurrentIndex()
            Keys.onRightPressed: incrementCurrentIndex()
        }

        Text {
            id: status
            anchors { top: users.bottom; topMargin: 10; horizontalCenter: users.horizontalCenter }
            color: "white"
            font.pixelSize: 14
            font.bold: true
        }
    }

    // ---- Top bar: session picker (left), power buttons (right) -------------
    Rectangle {
        id: topBar
        anchors { left: parent.left; right: parent.right; top: parent.top }
        height: 30
        color: "#e6f4f4f4"

        Row {
            anchors { left: parent.left; leftMargin: 8; verticalCenter: parent.verticalCenter }
            spacing: 6

            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: textConstants.session
                color: "#333333"
                font.pixelSize: 12
            }

            ComboBox {
                id: session
                width: 220
                height: 22
                anchors.verticalCenter: parent.verticalCenter
                arrowIcon: Qt.resolvedUrl("angle-down.png")
                model: sessionModel
                index: sessionModel.lastIndex
                font.pixelSize: 12
            }

            Text {
                anchors.verticalCenter: parent.verticalCenter
                leftPadding: 10
                text: textConstants.layout
                color: "#333333"
                font.pixelSize: 12
                visible: typeof keyboard !== "undefined" && keyboard.layouts.length > 1
            }

            LayoutBox {
                width: 90
                height: 22
                anchors.verticalCenter: parent.verticalCenter
                arrowIcon: Qt.resolvedUrl("angle-down.png")
                font.pixelSize: 12
                visible: typeof keyboard !== "undefined" && keyboard.layouts.length > 1
            }
        }

        Row {
            anchors { right: parent.right; rightMargin: 8; verticalCenter: parent.verticalCenter }
            spacing: 6

            ImageButton {
                width: 22; height: 22
                source: Qt.resolvedUrl("images/system_reboot.png")
                visible: sddm.canReboot
                onClicked: sddm.reboot()
            }
            ImageButton {
                width: 22; height: 22
                source: Qt.resolvedUrl("images/system_shutdown.png")
                visible: sddm.canPowerOff
                onClicked: sddm.powerOff()
            }
        }
    }

    Component.onCompleted: {
        if (users.currentItem)
            users.currentItem.forceActiveFocus()
    }
}
