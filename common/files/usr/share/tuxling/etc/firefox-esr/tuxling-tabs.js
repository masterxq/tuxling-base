// tuxling: shipped as /usr/share/tuxling/etc/firefox-esr/tuxling-tabs.js, /etc holds a link to it; every update replaces it.
// Own settings belong in a separate file in /etc/firefox-esr/. To replace this file, remove the link and put a
// copy in its place; the copy then misses later changes.
// Vertical tabs: no tab bar. With firefox-esr-mobile-config the tab strip stays hidden on a narrow screen until the
// tab counter in the navigation bar is tapped, so the page gets the height of the tab bar. Can be changed in the
// profile (about:mobile, about:config).
pref("sidebar.revamp", true);
pref("sidebar.verticalTabs", true);
