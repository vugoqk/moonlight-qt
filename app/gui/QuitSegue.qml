import QtQuick
import QtQuick.Controls

import ComputerManager 1.0
import Session 1.0

import "theme"

Item {
    id: quitPage

    readonly property bool hideMainToolbar: true
    property string quitRequestId: ""
    property string appName
    property var quitRunningAppFn
    property Session nextSession : null
    property string nextAppName : ""
    // 退出旧游戏后要接着启动的那个游戏的封面，转交给加载页当背景
    property string nextBoxArtUrl : ""

    property string stageText : qsTr("Quitting %1...").arg(appName)

    function quitAppCompleted(requestId, error)
    {
        if (quitRequestId !== requestId || stackView.currentItem !== quitPage) {
            return
        }
        quitRequestId = ""

        // Keep this page alive until its error dialog is dismissed.
        if (error !== undefined) {
            errorDialog.text = error
            errorDialog.open()
            console.error(error)
            return
        }

        if (nextSession !== null) {
            var component = Qt.createComponent("StreamSegue.qml")
            var segue = component.createObject(stackView, {"appName": nextAppName,
                                                                    "boxArtUrl": nextBoxArtUrl,
                                                                    "session": nextSession})
            stackView.replace(segue)
        }
        else {
            returnToApps()
        }
    }

    function returnToApps()
    {
        if (stackView.currentItem === quitPage) {
            stackView.pop()
        }
    }

    Connections {
        target: ComputerManager
        enabled: quitPage.quitRequestId !== ""
        function onQuitAppCompleted(requestId, error) {
            quitPage.quitAppCompleted(requestId, error)
        }
    }

    StackView.onActivated: {
        // The legacy stream-exit page is completed by its owning Session.
        if (quitRunningAppFn) {
            quitRequestId = quitRunningAppFn()
        }
    }

    StackView.onDeactivating: {
        quitRequestId = ""
        errorDialog.close()
    }

    // 和加载页同一套：Manrope 800 大字阶段文字 + 一条来回扫的酸性绿实心条，不用转圈
    Column {
        anchors.centerIn: parent
        width: Math.min(parent.width - Theme.spaceXl * 2, 620)
        spacing: Theme.spaceLg

        Text {
            id: stageLabel

            width: parent.width
            text: stageText
            color: Theme.text
            font.family: Theme.fontSans
            font.pointSize: 24
            font.weight: Font.ExtraBold
            font.letterSpacing: Theme.trackingTight(24)
            // 和加载页一致：咬着读条的左基线，不居中
            horizontalAlignment: Text.AlignLeft
            wrapMode: Text.Wrap
        }

        HardProgress {
            id: stageSpinner

            width: parent.width
        }
    }

    ErrorMessageDialog {
        id: errorDialog
        objectName: "quitAppError"
        parent: Overlay.overlay
        focus: true
        onClosed: Qt.callLater(quitPage.returnToApps)
    }
}
