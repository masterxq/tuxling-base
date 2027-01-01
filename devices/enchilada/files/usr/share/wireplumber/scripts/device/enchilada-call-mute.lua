-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- A muted call stays muted when its input or output changes.
--
-- The control 'Voice Capture Switch' mutes the uplink of a call, all sources
-- of the call verbs share it. WirePlumber stores a mute state for each route
-- and sets it whenever a profile gets active, off if there is none: another
-- microphone or a Bluetooth device would unmute the call. The inputs of a call
-- are therefore set here, without a mute state, and PipeWire takes over the
-- state of the control. The next call starts with the microphone on: q6voiced
-- resets the control at the end of a call, callaudiod unmutes at the start.

cutils = require ("common-utils")
devinfo = require ("device-info-cache")
log = Log.open_topic ("s-device")

-- Microphone devices of the UCM verbs for calls, the other verbs have none of
-- these names
CALL_INPUTS = {
  ["[In] Mic"] = true,
  ["[In] Headset2"] = true,
  ["[In] Bluetooth"] = true,
}
reported = nil		-- last state of the microphone in the log

function setInputRoute (device, device_id, route, info)
  local stored = route.props or {}
  -- defaults as in device/apply-routes
  local volumes = stored.channelVolumes or {
    tonumber (device.properties ["device.routes.default-source-volume"])
        or tonumber (device.properties ["device.routes.default-sink-volume"])
        or Settings.get_float ("device.routes.default-source-volume")
  }
  table.insert (volumes, 1, "Spa:Float")

  local props = {
    "Spa:Pod:Object:Param:Props", "Route",
    channelVolumes = Pod.Array (volumes),
  }
  if stored.channelMap then
    table.insert (stored.channelMap, 1, "Spa:Enum:AudioChannel")
    props.channelMap = Pod.Array (stored.channelMap)
  end

  device:set_param ("Route", Pod.Object {
    "Spa:Pod:Object:Param:Route", "Route",
    index = info.index,
    device = tonumber (device_id),
    props = Pod.Object (props),
    save = false,
  })
end

SimpleEventHook {
  name = "device/enchilada-call-mute",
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

    local others = {}
    for device_id, json in pairs (selected) do
      local route = Json.Raw (json):parse ()
      local info = devinfo.find_route_info (dev_info, route, false)

      if info and CALL_INPUTS [info.name] then
        setInputRoute (device, device_id, route, info)
      else
        others [device_id] = json
      end
    end
    event:set_data ("selected-routes", others)
  end
}:register ()

SimpleEventHook {
  name = "device/enchilada-call-mute-log",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "device-params-changed" },
      Constraint { "event.subject.param-id", "=", "Route" },
      Constraint { "device.name", "=", "alsa_card.platform-sound" },
    },
  },
  execute = function (event)
    local device = event:get_subject ()
    local state = nil

    for p in device:iterate_params ("Route") do
      local route = cutils.parseParam (p, "Route")
      if route and CALL_INPUTS [route.name] and route.props then
        local props = route.props.properties or route.props
        state = string.format ("call: microphone %s %s", route.name,
            props.mute and "muted" or "on")
      end
    end
    if state and state ~= reported then
      log:notice (device, state)
    end
    reported = state
  end
}:register ()
