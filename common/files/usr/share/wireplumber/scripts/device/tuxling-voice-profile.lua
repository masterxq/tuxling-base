-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- A stored "Voice Call" profile is only valid during a call.
--
-- WirePlumber selects the "Voice Call" profile of a card itself while
-- ModemManager reports a call (device/find-voice-call-profile.lua) and runs
-- the normal profile selection again when the call ends. That selection
-- starts with the stored profile. If a client sets the call profile by hand
-- once (callaudiod through the PulseAudio API, pactl, wpctl), "Voice Call"
-- becomes the stored profile and the card stays in it for good: the speech
-- path to the modem is open without a call, and the next call brings no
-- profile change that would open it.
--
-- This hook runs right after the stored profile was looked up and drops it
-- when it is a call profile and no call is active, so the preferred or best
-- profile is selected instead.

log = Log.open_topic ("s-device")

mm = Plugin.find ("modem-manager")
-- A call that was active when WirePlumber started can have been announced
-- before this script connected to "voice-call-start"; the plugin action
-- "get-active-calls" gives the current state (WirePlumber without it: false).
local ok, n = pcall (mm.call, mm, "get-active-calls")
in_call = ok and type (n) == "number" and n > 0
mm:connect ("voice-call-start", function ()
  in_call = true
end)
mm:connect ("voice-call-stop", function ()
  in_call = false
end)

SimpleEventHook {
  name = "device/tuxling-drop-stored-voice-profile",
  after = "device/find-stored-profile",
  before = "device/find-preferred-profile",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "select-profile" },
    },
  },
  execute = function (event)
    local selected_profile = event:get_data ("selected-profile")

    if in_call or not selected_profile then
      return
    end

    if string.find (selected_profile.name, "^Voice Call") then
      log:info (event:get_subject (), string.format (
          "Not restoring call profile '%s' without a call",
          selected_profile.name))
      event:set_data ("selected-profile", nil)
    end
  end
}:register ()
