import QtQuick 2.6

Rectangle {
    id: scene
    width: 360; height: 720
    color: "#061c2c"
    property real targetX: width / 2
    property real targetY: height / 2
    property bool active: false

    Rectangle { x: 16; y: 106; width: 328; height: 508; radius: 24; color: "#10354a" }
    Rectangle { x: 32; y: 124; width: 36; height: 6; radius: 3; color: "#ff726a" }
    Rectangle { x: 292; y: 590; width: 36; height: 6; radius: 3; color: "#529fff" }
    Rectangle { x: 32; y: 359; width: 296; height: 2; color: "#29566c" }
    Rectangle { x: 179; y: 148; width: 2; height: 424; color: "#29566c" }
    Rectangle {
        id: orbit
        x: 42; y: 188; width: 36; height: 36; radius: 18; color: "#ffd582"
        SequentialAnimation on x {
            loops: Animation.Infinite
            NumberAnimation { to: 282; duration: 1250; easing.type: Easing.InOutSine }
            NumberAnimation { to: 42; duration: 1250; easing.type: Easing.InOutSine }
        }
        Rectangle { x: 12; y: 12; width: 12; height: 12; radius: 6; color: "#10354a" }
    }
    Rectangle {
        x: scene.targetX - 28; y: scene.targetY - 28
        width: 56; height: 56; radius: 28
        color: scene.active ? "#ff726a" : "#40e5d1"
        Rectangle { x: 5; y: 5; width: 46; height: 46; radius: 23; color: "#10354a" }
        Rectangle { x: 21; y: 21; width: 14; height: 14; radius: 7; color: parent.color }
    }
    MouseArea {
        anchors.fill: parent
        function moveTo(px, py) { scene.targetX = px; scene.targetY = py }
        onPressed: { scene.active = true; moveTo(mouse.x, mouse.y) }
        onPositionChanged: if (pressed) moveTo(mouse.x, mouse.y)
        onReleased: { moveTo(mouse.x, mouse.y); scene.active = false }
        onCanceled: scene.active = false
    }
}
