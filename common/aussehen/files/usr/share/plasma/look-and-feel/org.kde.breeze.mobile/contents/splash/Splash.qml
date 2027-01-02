/*
    SPDX-FileCopyrightText: 2027 masterxq
    SPDX-License-Identifier: GPL-3.0-or-later
*/

// Plasma enters the package it takes its appearance from as the splash theme (~/.config/kdedefaults/ksplashrc), whatever
// the defaults of that package say. So org.kde.breeze.mobile needs a splash of its own: it shows that of tuxling.
import QtQuick

Loader {
    property int stage

    source: "file:///usr/share/plasma/look-and-feel/org.tuxling.splash/contents/splash/Splash.qml"
    onStageChanged: if (item) item.stage = stage
    onLoaded: item.stage = stage
}
