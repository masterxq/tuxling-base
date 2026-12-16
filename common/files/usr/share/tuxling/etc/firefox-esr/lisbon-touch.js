// tuxling: shipped as /usr/share/tuxling/etc/firefox-esr/lisbon-touch.js, /etc holds a link to it; every update replaces it.
// Own settings belong in a separate file in /etc/firefox-esr/. To replace this file, remove the link and put a
// copy in its place; the copy then misses later changes.
// Context menu by a long press (address bar and pages: copy, paste, copy link);
// Firefox on Linux does not switch it on by itself. Selecting text with the finger (handles, bar) is on for
// touch screens by default (layout.accessiblecaret.enabled_on_touch). Can be changed in the profile (about:config).
pref("ui.click_hold_context_menus", true);
