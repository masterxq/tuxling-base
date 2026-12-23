// SPDX-License-Identifier: GPL-3.0-or-later
// KWin script, loaded by alltag-waechter.py: names the active window in the journal.
const w = workspace.activeWindow;
print("tuxling-alltag window: " + (w ? w.resourceClass + (w.fullScreen ? " (fullscreen)" : "") : "none"));
