import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import WindowsWindowChrome 1.0

import "theme"

Rectangle {
    id: frame

    color: Theme.ink
    readonly property int titleHeight: 56
    readonly property bool pending: streamPending
    property string notification: ""
    property string draggedLabel: ""
    property point dragPosition
    property bool dragOutside: false
    property bool dragOverWindow: false
    property bool closing: false
    property DragHandler activeTabDrag: null
    readonly property bool draggingTab: activeTabDrag !== null && activeTabDrag.active

    function finishTabDrag(handler) {
        if (activeTabDrag !== handler)
            return
        activeTabDrag = null
        dragOutside = false
        dragOverWindow = false
        if (streamTabs)
            streamTabs.trackDrag(false)
    }

    WindowsWindowChrome {
        id: windowChrome
        window: streamWindow
        titleBar: hostCaption
        additionalDragArea: dragSpacer
    }

    Component.onCompleted: windowChrome.activate()

    function prepareForTeardown() {
        closing = true
    }

    function updateCaptionHint(anchorItem, hovered, text) {
        if (hovered && !closing) {
            captionHint.delayElapsed = false
            captionHint.anchorItem = anchorItem
            captionHint.hintText = text
            captionHintDelay.restart()
        } else if (captionHint.anchorItem === anchorItem) {
            captionHint.anchorItem = null
        }
    }

    // The native video child covers Qt Quick items below the caption. Keep
    // its hover hints above the video in input-transparent tool windows.
    Window {
        id: captionHint
        objectName: "streamCaptionHint"

        property Item anchorItem: null
        property string hintText: ""
        readonly property bool available: anchorItem !== null && anchorItem.visible &&
                streamWindow.visible && streamWindow.active && caption.visible &&
                !frame.draggingTab && !frame.closing
        property bool delayElapsed: false
        property real anchorX: 0

        transientParent: streamWindow
        flags: Qt.ToolTip | Qt.FramelessWindowHint | Qt.WindowDoesNotAcceptFocus | Qt.WindowTransparentForInput
        color: "transparent"
        width: Math.max(1, Math.min(frame.width - 8, Math.ceil(hintLabel.implicitWidth) + 16))
        height: Math.ceil(hintLabel.implicitHeight) + 10
        x: streamWindow.x + Math.max(4, Math.min(frame.width - width - 4, anchorX - width / 2))
        y: streamWindow.y + caption.height
        visible: available && delayElapsed

        onAvailableChanged: {
            if (!available) {
                delayElapsed = false
                captionHintDelay.stop()
            }
        }

        Timer {
            id: captionHintDelay
            interval: 650
            onTriggered: {
                if (captionHint.available) {
                    const anchorItem = captionHint.anchorItem
                    captionHint.anchorX = anchorItem.mapToItem(frame, anchorItem.width / 2, 0).x
                    captionHint.delayElapsed = true
                }
            }
        }

        Rectangle {
            anchors.fill: parent
            radius: 3
            color: Theme.surface2
            border.color: Theme.lineStrong

            Text {
                id: hintLabel
                anchors.fill: parent
                anchors.leftMargin: 8
                anchors.rightMargin: 8
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
                text: captionHint.hintText
                color: Theme.text
                font.family: Theme.fontSans
                font.pointSize: Theme.fontBody
            }
        }
    }

    Connections {
        target: streamTabs
        function onNotificationChanged() {
            frame.notification = streamTabs.notification
            notificationTimer.restart()
        }
    }

    Timer {
        id: notificationTimer
        interval: 6500
        onTriggered: frame.notification = ""
    }

    Window {
        transientParent: streamWindow
        flags: Qt.Tool | Qt.FramelessWindowHint | Qt.WindowStaysOnTopHint
               | Qt.WindowDoesNotAcceptFocus | Qt.WindowTransparentForInput
        color: "transparent"
        width: 208
        height: 44
        x: frame.dragPosition.x - 28
        y: frame.dragPosition.y + 10
        opacity: frame.dragOutside ? 0.96 : 0
        visible: !frame.closing && frame.draggingTab && (frame.dragOutside || opacity > 0)
        Behavior on opacity {
            enabled: frame.draggingTab
            NumberAnimation { duration: Theme.durFast; easing.type: Theme.easing }
        }

        Rectangle {
            anchors.fill: parent
            color: frame.dragOverWindow ? Theme.accentSoft : Theme.surface2
            border.color: Theme.accent

            Text {
                anchors { fill: parent; leftMargin: Theme.spaceMd; rightMargin: Theme.spaceMd }
                text: frame.draggedLabel
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
                font.family: Theme.fontSans
                font.pointSize: Theme.fontBody
                font.weight: Font.DemiBold
                color: Theme.text
            }
        }
    }

    Rectangle {
        id: caption
        visible: !windowChrome.fullscreen
        anchors { left: parent.left; top: parent.top; right: parent.right }
        height: frame.titleHeight
        color: Theme.ink

        Rectangle {
            anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
            height: streamTabs.dropHighlighted ? 3 : 1
            color: streamTabs.dropHighlighted ? Theme.accent : Theme.line
            Behavior on height {
                enabled: streamTabs.dropHighlighted
                NumberAnimation { duration: Theme.durFast; easing.type: Theme.easing }
            }
            Behavior on color {
                enabled: streamTabs.dropHighlighted
                ColorAnimation { duration: Theme.durFast }
            }
        }

        RowLayout {
            anchors { fill: parent; leftMargin: Theme.spaceLg }
            spacing: Theme.spaceSm

            Item {
                id: hostCaption
                readonly property real maxWidth: Math.max(96, (caption.width - windowButtons.implicitWidth - 96) * 0.45)
                Layout.preferredWidth: tabs.count > 0
                                       ? Math.min(maxWidth, 24 + 2 * Theme.spaceSm
                                                  + Math.ceil(Math.min(titleMetrics.advanceWidth, builtInTitleMetrics.advanceWidth)) + 1)
                                       : -1
                Layout.fillWidth: tabs.count === 0
                Layout.fillHeight: true

                TextMetrics {
                    id: titleMetrics
                    font: hostText.font
                    text: streamTabs.title
                }

                TextMetrics {
                    id: builtInTitleMetrics
                    font: hostText.font
                    // The longest application name in Foundation Sunshine's Windows app list.
                    text: streamTabs.hostName + " · Steam Big Picture 模式"
                }

                RowLayout {
                    anchors { fill: parent; rightMargin: Theme.spaceSm }
                    spacing: Theme.spaceSm

                    Image {
                        source: "qrc:/res/moonlight.svg"
                        sourceSize: Qt.size(32, 32)
                        Layout.preferredWidth: 24
                        Layout.preferredHeight: 24
                        fillMode: Image.PreserveAspectFit
                    }

                    Text {
                        id: hostText
                        objectName: "streamHostTitle"
                        Layout.fillWidth: true
                        text: frame.notification || streamTabs.title
                        elide: Text.ElideRight
                        color: frame.notification ? Theme.danger : Theme.text
                        font.family: Theme.fontSans
                        font.pointSize: Theme.fontRowTitle
                        font.weight: Font.Bold

                        Accessible.name: text
                        HoverHandler { id: hostHover }
                        readonly property bool wantsCaptionHint: hostHover.hovered && truncated
                        onWantsCaptionHintChanged: frame.updateCaptionHint(hostText, wantsCaptionHint, text)
                    }
                }
            }

            ListView {
                id: tabs
                readonly property int maximumTabWidth: 180
                readonly property int naturalWidth: count * maximumTabWidth + Math.max(0, count - 1) * spacing
                Layout.fillHeight: true
                Layout.fillWidth: count > 0
                Layout.preferredWidth: naturalWidth
                Layout.maximumWidth: naturalWidth
                Layout.minimumWidth: 0
                model: streamTabs.tabs
                currentIndex: streamTabs.selectedIndex
                clip: true
                spacing: Theme.spaceXs
                orientation: ListView.Horizontal
                boundsBehavior: Flickable.StopAtBounds
                interactive: contentWidth > width
                keyNavigationEnabled: false
                visible: count > 0

                onCurrentIndexChanged: if (currentIndex >= 0) positionViewAtIndex(currentIndex, ListView.Contain)

                WheelHandler {
                    acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                    onWheel: function(event) {
                        const delta = event.pixelDelta.x || event.pixelDelta.y || event.angleDelta.y / 2
                        tabs.contentX = Math.max(0, Math.min(tabs.contentWidth - tabs.width, tabs.contentX - delta))
                    }
                }

                delegate: Item {
                    id: tab
                    required property int index
                    required property var modelData
                    readonly property bool selected: ListView.isCurrentItem
                    readonly property bool switching: streamTabs.requestedTab === modelData.id
                    width: Math.max(96, Math.min(tabs.maximumTabWidth, (tabs.width - (tabs.count - 1) * tabs.spacing) / tabs.count))
                    height: tabs.height
                    z: drag.active ? 1 : 0

                    Rectangle {
                        anchors { left: parent.left; right: parent.right; bottom: parent.bottom; bottomMargin: 1 }
                        height: parent.height - 8
                        color: tab.selected || drag.active ? Theme.accentSoft : (hover.hovered || tab.switching) ? Theme.surface2 : "transparent"
                        Behavior on color { ColorAnimation { duration: Theme.durFast } }

                        transform: Translate {
                            x: drag.active && !frame.dragOutside
                               ? Math.max(tabs.contentX - tab.x, Math.min(drag.activeTranslation.x,
                                                                        tabs.contentX + tabs.width - tab.x - tab.width)) : 0
                            Behavior on x {
                                enabled: !drag.active
                                NumberAnimation { duration: Theme.durFast; easing.type: Theme.easing }
                            }
                        }

                        Rectangle {
                            anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
                            height: tab.selected ? 3 : 0
                            color: Theme.accent
                            Behavior on height { NumberAnimation { duration: Theme.durFast; easing.type: Theme.easing } }
                        }

                        Item {
                            id: tabBody
                            anchors { left: parent.left; top: parent.top; bottom: parent.bottom; right: removeButton.visible ? removeButton.left : parent.right }

                            Accessible.role: Accessible.PageTab
                            Accessible.name: tab.modelData.label
                            Accessible.focusable: !frame.pending
                            Accessible.selected: tab.selected
                            Accessible.onPressAction: streamTabs.select(tab.modelData.id)
                            activeFocusOnTab: !frame.pending
                            Keys.onReturnPressed: streamTabs.select(tab.modelData.id)
                            Keys.onSpacePressed: streamTabs.select(tab.modelData.id)

                            Text {
                                anchors {
                                    left: parent.left
                                    right: switchProgress.visible ? switchProgress.left : parent.right
                                    verticalCenter: parent.verticalCenter
                                    leftMargin: Theme.spaceMd
                                    rightMargin: Theme.spaceXs
                                }
                                text: tab.modelData.label
                                elide: Text.ElideRight
                                font.family: Theme.fontSans
                                font.pointSize: Theme.fontBody
                                font.weight: tab.selected ? Font.Bold : Font.DemiBold
                                color: tab.selected || hover.hovered ? Theme.text : Theme.textDim
                            }

                            BusyIndicator {
                                id: switchProgress
                                anchors { right: parent.right; rightMargin: Theme.spaceXs; verticalCenter: parent.verticalCenter }
                                width: 16
                                height: 16
                                padding: 0
                                running: tab.switching
                                visible: running
                            }

                            HoverHandler { id: hover }
                            TapHandler {
                                enabled: !frame.pending
                                onTapped: streamTabs.select(tab.modelData.id)
                            }
                            DragHandler {
                                id: drag
                                enabled: !frame.pending
                                target: null
                                cursorShape: Qt.ClosedHandCursor
                                property point lastPosition

                                function updatePreview() {
                                    lastPosition = tabBody.mapToItem(caption, centroid.position)
                                    frame.dragOverWindow = streamTabs.trackDrag(true)
                                    frame.dragPosition = streamTabs.pointerPosition()
                                    frame.draggedLabel = tab.modelData.label
                                    frame.dragOutside = frame.dragOverWindow || lastPosition.x < 0
                                                        || lastPosition.x >= caption.width || lastPosition.y < 0
                                                        || lastPosition.y >= caption.height
                                }

                                onActiveChanged: {
                                    if (active) {
                                        frame.activeTabDrag = drag
                                        updatePreview()
                                    } else {
                                        frame.finishTabDrag(drag)
                                    }
                                }
                                onActiveTranslationChanged: if (frame.draggingTab && frame.activeTabDrag === drag) updatePreview()
                                onGrabChanged: function(transition) {
                                    if (transition !== PointerDevice.UngrabExclusive && transition !== PointerDevice.CancelGrabExclusive)
                                        return
                                    frame.finishTabDrag(drag)
                                    if (transition === PointerDevice.UngrabExclusive) {
                                        const position = caption.mapToItem(tabs, lastPosition)
                                        streamTabs.drop(tab.modelData.id, tabs.indexAt(tabs.contentX + position.x, 10))
                                    }
                                }
                                Component.onDestruction: if (frame) frame.finishTabDrag(drag)
                            }
                        }

                        AbstractButton {
                            id: removeButton
                            visible: tab.modelData.remove
                            anchors { right: parent.right; verticalCenter: parent.verticalCenter; rightMargin: Theme.spaceXs }
                            width: 25
                            height: 25
                            hoverEnabled: true
                            Accessible.name: qsTr("Remove %1").arg(tab.modelData.label)
                            onHoveredChanged: frame.updateCaptionHint(removeButton, hovered, removeButton.Accessible.name)
                            onClicked: streamTabs.remove(tab.modelData.id)

                            background: Rectangle {
                                color: removeButton.hovered || removeButton.visualFocus ? Theme.surface2 : "transparent"
                                Behavior on color { ColorAnimation { duration: Theme.durFast } }
                            }

                            contentItem: Text {
                                text: "×"
                                color: removeButton.hovered ? Theme.danger : Theme.textDim
                                font.pixelSize: 18
                                horizontalAlignment: Text.AlignHCenter
                                verticalAlignment: Text.AlignVCenter
                            }
                        }
                    }
                }
            }

            AbstractButton {
                id: addButton
                visible: streamTabs.canCreate
                Layout.preferredWidth: 34
                Layout.preferredHeight: 34
                hoverEnabled: true
                Accessible.name: qsTr("Create virtual display")
                onHoveredChanged: frame.updateCaptionHint(addButton, hovered, addButton.Accessible.name)
                onClicked: streamTabs.add()
                background: Rectangle {
                    color: addButton.hovered || addButton.visualFocus ? Theme.accentSoft : "transparent"
                    border.color: addButton.hovered || addButton.visualFocus ? Theme.accent : Theme.line
                    Behavior on color { ColorAnimation { duration: Theme.durFast } }
                }
                contentItem: Text {
                    text: "+"
                    color: addButton.hovered ? Theme.accent : Theme.text
                    font.pixelSize: 21
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
            }

            Item {
                id: dragSpacer
                visible: tabs.count > 0
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.preferredWidth: 0

            }

            NavigableToolButton {
                id: streamingMenu
                objectName: "streamTitleBarMenu"
                visible: streamTabs.menuAvailable
                Layout.preferredWidth: 40
                Layout.preferredHeight: 36
                background: Item {}
                contentItem: Item {
                    Image {
                        anchors.centerIn: parent
                        width: 32
                        height: 32
                        source: !streamingMenu.visible ? ""
                                : (streamingMenu.hovered || streamingMenu.visualFocus || streamingMenu.down)
                                  ? "image://stream-menu-button/highlighted" : "image://stream-menu-button/normal"
                    }
                }
                Accessible.name: qsTr("Streaming menu")
                onHoveredChanged: frame.updateCaptionHint(streamingMenu, hovered, streamingMenu.Accessible.name)
                onClicked: {
                    const anchor = mapToGlobal(width / 2, height)
                    streamTabs.openMenu(Math.round(anchor.x), Math.round(anchor.y))
                }
            }

            Row {
                id: windowButtons
                WindowControlButton {
                    id: minimizeButton
                    toolTipEnabled: false
                    controlType: "minimize"
                    accessibleName: qsTranslate("main", "Minimize")
                    highlightColor: Theme.acid
                    onClicked: windowChrome.minimize()
                    onHoveredChanged: frame.updateCaptionHint(minimizeButton, hovered, minimizeButton.accessibleName)
                }
                WindowControlButton {
                    id: maximizeButton
                    toolTipEnabled: false
                    controlType: windowChrome.maximized ? "restore" : "maximize"
                    accessibleName: windowChrome.maximized ? qsTranslate("main", "Restore") : qsTranslate("main", "Maximize")
                    highlightColor: Theme.accent
                    onClicked: windowChrome.toggleMaximized()
                    onHoveredChanged: frame.updateCaptionHint(maximizeButton, hovered, maximizeButton.accessibleName)
                }
                WindowControlButton {
                    id: closeButton
                    toolTipEnabled: false
                    controlType: "close"
                    accessibleName: qsTranslate("main", "Close")
                    highlightColor: Theme.danger
                    onClicked: windowChrome.close()
                    onHoveredChanged: frame.updateCaptionHint(closeButton, hovered, closeButton.accessibleName)
                }
            }
        }
    }

    ColumnLayout {
        visible: frame.pending
        anchors.centerIn: parent
        spacing: Theme.spaceMd

        BusyIndicator {
            Layout.alignment: Qt.AlignHCenter
            running: frame.pending
        }

        Text {
            Layout.alignment: Qt.AlignHCenter
            text: qsTr("Opening display…")
            font.family: Theme.fontSans
            font.pointSize: Theme.fontBody
            color: Theme.textDim
        }
    }
}
