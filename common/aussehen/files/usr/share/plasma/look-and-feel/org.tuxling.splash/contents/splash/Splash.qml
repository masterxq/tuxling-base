/*
    SPDX-FileCopyrightText: 2026 masterxq
    SPDX-License-Identifier: GPL-3.0-or-later
*/

import QtQuick

Rectangle {
    id: root
    color: "#0F1218"

    property int stage
    readonly property bool hochkant: height > width

    Image {
        anchors.fill: parent
        fillMode: Image.PreserveAspectCrop
        source: root.hochkant ? "images/bootbild-1440x3200.jpg" : "images/bootbild-3840x2160.jpg"
    }

    // progress below the lettering
    Rectangle {
        id: spur
        width: Math.round(Math.min(root.width, root.height) * 0.28)
        height: Math.max(3, Math.round(Math.min(root.width, root.height) * 0.006))
        radius: height / 2
        anchors.horizontalCenter: parent.horizontalCenter
        y: Math.round(root.height * (root.hochkant ? 0.655 : 0.85))
        color: "#2B313A"

        Rectangle {
            height: parent.height
            radius: parent.radius
            width: parent.width * Math.min(root.stage, 5) / 5
            color: "#E8833A"
            Behavior on width {
                NumberAnimation { duration: 400; easing.type: Easing.OutCubic }
            }
        }
    }
}
