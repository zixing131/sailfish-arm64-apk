import QtQuick 2.6

Rectangle {
    width: 360; height: 56; color: "#061c2c"
    Rectangle { x: 33; y: 23; width: 10; height: 10; radius: 5; color: "#40e5d1" }
    Text {
        x: 54; anchors.verticalCenter: parent.verticalCenter
        font.family: "Liberation Sans"; font.pixelSize: 15
        color: "#c8eee9"; text: "Wayland  /  Qt Quick 5.6.3  /  Mesa"
    }
}
