-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- The first call on the loudspeaker starts at the top of its volume control.
--
-- The control ends at the level the phone always played calls at (UCM verb
-- "Voice Call", device "Speaker2"). WirePlumber has one start level for all
-- outputs of a device without a stored volume, here -6 dB, which fits the
-- earpiece and the headphones: their controls end higher. The loudspeaker
-- would start 6 dB too quiet. A stored volume is not touched.

devinfo = require ("device-info-cache")
log = Log.open_topic ("s-device")

SimpleEventHook {
  name = "device/enchilada-call-speaker-level",
  after = "device/apply-route-props",
  before = "device/apply-routes",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "select-routes" },
    },
  },
  execute = function (event)
    local device = event:get_subject ()
    if device.properties ["device.name"] ~= "alsa_card.platform-sound" then
      return
    end

    local selected = event:get_data ("selected-routes")
    local dev_info = selected and devinfo:get_device_info (device)
    if not dev_info then
      return
    end

    local new, changed = {}, false
    for device_id, json in pairs (selected) do
      local route = Json.Raw (json):parse ()
      local info = devinfo.find_route_info (dev_info, route, false)

      new [device_id] = json
      if info and info.name == "[Out] Speaker2" and
          not (route.props and route.props.channelVolumes) then
        local props = {}
        for k, v in pairs (route.props or {}) do
          props [k] = type (v) == "table" and Json.Array (v) or v
        end
        props.channelVolumes = Json.Array { 1.0 }
        new [device_id] = Json.Object {
          index = route.index,
          props = Json.Object (props),
        }:to_string ()
        changed = true
        log:info (device, "no stored volume for calls on the loudspeaker, full level")
      end
    end

    if changed then
      event:set_data ("selected-routes", new)
    end
  end
}:register ()
