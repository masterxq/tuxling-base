// tuxling: shipped as /usr/share/tuxling/etc/firefox-esr/lisbon-video.js, /etc holds a link to it; every update replaces it.
// Own settings belong in a separate file in /etc/firefox-esr/. To replace this file, remove the link and put a
// copy in its place; the copy then misses later changes.
// lisbon: video decoding in hardware through VA-API (v4l2-request-va-driver, docs/video.md). Firefox reads all
// files in /etc/firefox-esr as default settings; in the profile (about:config) everything stays changeable.
// Firefox does not list panfrost as approved hardware: force VA-API.
pref("media.hardware-video-decoding.enabled", true);
pref("media.hardware-video-decoding.force-enabled", true);
pref("media.ffmpeg.vaapi.enabled", true);
// VP8/VP9/H.264 through the FFmpeg of the system instead of the built-in ffvpx
pref("media.ffvpx.enabled", false);
// The decoder cannot do AV1; without AV1 sites like YouTube deliver VP9, which runs in hardware
pref("media.av1.enabled", false);
