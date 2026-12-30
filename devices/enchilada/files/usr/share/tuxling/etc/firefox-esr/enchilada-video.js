// tuxling: shipped as /usr/share/tuxling/etc/firefox-esr/enchilada-video.js, /etc holds a link to it; every update replaces it.
// Own settings belong in a separate file in /etc/firefox-esr/. To replace this file, remove the link and put a
// copy in its place; the copy then misses later changes.
// The video decoder of the SDM845 cannot do AV1; without AV1 sites like YouTube deliver VP9, which runs in hardware
// (VA-API, qcom-va-driver). In the profile (about:config) this stays changeable.
pref("media.av1.enabled", false);
