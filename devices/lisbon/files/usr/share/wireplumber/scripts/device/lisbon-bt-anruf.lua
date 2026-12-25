-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- lisbon: the speech of a call through a Bluetooth headset or hands-free set.
--
-- The modem speaks over PCM 2 of the sound card. For the receiver, loudspeaker
-- and wired headset the verb "Voice Call" connects PCM 2 with the codec in
-- hardware. The verb "Voice Call Bluetooth" connects PCM 2 with two memory
-- interfaces instead: its sink takes the uplink to the modem, its source gives
-- the downlink from the modem. This script
--  - selects that verb while a call is active, a Bluetooth device with a
--    hands-free profile is connected and the call does not use the
--    loudspeaker (the loudspeaker of the call UI selects a "Voice Call"
--    profile with the speaker; turning it off again comes back here),
--  - switches the Bluetooth device to its hands-free profile for the call and
--    back to the profile it had before,
--  - links the nodes of the verb with the Bluetooth device directly (no
--    loopback in between) and makes the Bluetooth device the default sink, so
--    the volume keys act on the headset and other sounds play there; while the
--    call uses the card with a Bluetooth device connected, the sink of the card
--    is the default sink. After the call the default sink configured before
--    comes back (a car connection, the loudspeaker), unless another one was
--    chosen meanwhile,
--  - goes back to the best other "Voice Call" profile when the Bluetooth device
--    goes away during the call,
--  - offers the outputs of the call to the call UI and follows its choice. In
--    the metadata object "default", subject 0:
--      call.audio.routes        JSON array of { id, name }
--      call.audio.route         id of the output in use
--      call.audio.route.wanted  id the user asked for (written by the UI)
--    The ids are earpiece or headset (wired), speaker and bt. With earpiece or
--    headset wanted the call stays off Bluetooth until bt is wanted, another
--    Bluetooth device connects or the call ends. The speaker is switched by
--    callaudiod, here it is only shown.
-- Several Bluetooth devices: the one that is the default sink, else the one
-- connected last. While a call runs on a Bluetooth device, the automatic
-- profile switch of WirePlumber (autoswitch-bluetooth-profile.lua) must not
-- take it back to A2DP: it only counts capture streams, not links between
-- devices.

log = Log.open_topic ("s-device")
cutils = require ("common-utils")

VERB = "Voice Call Bluetooth"
DEBOUNCE_MS = 100

in_call = false
links = nil		-- links of the call { key, ... }
bt_restore = {}		-- bluez device bound-id -> profile name before the call
bt_order = {}		-- bluez device bound-id -> sequence of connection
bt_seq = 0
call_bt = nil		-- bound-id of the Bluetooth device the call runs on
saved_default = nil	-- { ours = sink name set for the call, sent = not in the metadata yet, previous = raw value
			-- before or nil, bt = Bluetooth sink the call used last }
pending = nil
wanted = nil		-- output the user asked for in this call
published = {}		-- metadata key -> value set by this script

devices_om = ObjectManager { Interest { type = "device" } }
nodes_om = ObjectManager { Interest { type = "node" } }
ports_om = ObjectManager { Interest { type = "port" } }
metadata_om = ObjectManager {
  Interest {
    type = "metadata",
    Constraint { "metadata.name", "=", "default" },
  }
}

function enumProfiles (dev)
  local list = {}
  for p in dev:iterate_params ("EnumProfile") do
    local profile = cutils.parseParam (p, "EnumProfile")
    if profile then
      table.insert (list, profile)
    end
  end
  return list
end

function currentProfile (dev)
  for p in dev:iterate_params ("Profile") do
    local profile = cutils.parseParam (p, "Profile")
    if profile then
      return profile
    end
  end
  return nil
end

function setProfile (dev, profile)
  log:info (dev, "lisbon-bt-anruf: profile " .. profile.name)
  dev:set_params ("Profile", Pod.Object {
    "Spa:Pod:Object:Param:Profile", "Profile",
    index = profile.index,
    save = false,
  })
end

function findProfile (dev, name)
  for _, p in ipairs (enumProfiles (dev)) do
    if p.name == name then
      return p
    end
  end
  return nil
end

function isHeadsetProfile (p)
  return p.name:find ("^headset%-head%-unit") ~= nil
end

-- best hands-free profile of a Bluetooth device (mSBC before CVSD by priority)
function headsetProfile (dev)
  local best = nil
  for _, p in ipairs (enumProfiles (dev)) do
    if isHeadsetProfile (p) and p.available ~= "no" and
        (best == nil or p.priority > best.priority) then
      best = p
    end
  end
  return best
end

function cardDevice ()
  for dev in devices_om:iterate { Constraint { "device.api", "=", "alsa" } } do
    if findProfile (dev, VERB) then
      return dev
    end
  end
  return nil
end

-- device of the configured default sink; while the default of this script is set, the Bluetooth device the call
-- used last or the default of before the call
function defaultSinkDevice ()
  local metadata = metadata_om:lookup ()
  if not metadata then
    return nil
  end
  local _, name = configuredSink (metadata)
  if saved_default and name == saved_default.ours then
    local previous = saved_default.previous
    name = saved_default.bt or (previous and Json.Raw (previous):parse ().name)
  end
  if not name then
    return nil
  end
  local node = nodes_om:lookup { Constraint { "node.name", "=", name } }
  return node and node.properties ["device.id"]
end

function btDevice ()
  local found, found_hp, found_rank = nil, nil, -1
  local default_dev = defaultSinkDevice ()
  for dev in devices_om:iterate { Constraint { "device.api", "=", "bluez5" } } do
    local hp = headsetProfile (dev)
    local id = dev ["bound-id"]
    local rank = (bt_order [id] or 0) + (tostring (id) == default_dev and 1000000 or 0)
    if hp and rank > found_rank then
      found, found_hp, found_rank = dev, hp, rank
    end
  end
  return found, found_hp
end

-- the profile a call goes back to without Bluetooth: best "Voice Call" profile without the loudspeaker
function fallbackProfile (card)
  local best = nil
  for _, p in ipairs (enumProfiles (card)) do
    if p.name:find ("^Voice Call") and p.name ~= VERB and not p.name:find ("Speaker") and
        p.available ~= "no" and (best == nil or p.priority > best.priority) then
      best = p
    end
  end
  return best
end

-- sink or source of a device; the hands-free source of a Bluetooth device is "Audio/Source/Internal" behind the
-- loopback source WirePlumber shows for it (bluez5.loopback), the loopback itself is not taken
function deviceNode (dev, class)
  for node in nodes_om:iterate {
    Constraint { "device.id", "=", tostring (dev ["bound-id"]), type = "pw" },
    Constraint { "media.class", "#", class .. "*", type = "pw-global" },
  } do
    if node.properties ["bluez5.loopback"] ~= "true" then
      return node
    end
  end
  return nil
end

-- node of the Bluetooth verb on the card; nodes of the profile before can still be there right after the switch
function cardNode (card, class)
  return nodes_om:lookup {
    Constraint { "device.id", "=", tostring (card ["bound-id"]), type = "pw" },
    Constraint { "media.class", "=", class, type = "pw-global" },
    Constraint { "device.profile.name", "#", VERB .. ":*", type = "pw" },
  }
end

DEFAULT_SINK = "default.configured.audio.sink"

-- raw value and sink name; a value of this script counts from the moment it is sent
function configuredSink (metadata)
  local value = metadata:find (0, DEFAULT_SINK)
  if saved_default and saved_default.sent then
    return value, saved_default.ours
  end
  return value, value and Json.Raw (value):parse ().name
end

-- sink of the card in a "Voice Call" profile other than the Bluetooth verb; the one of the profile before can still
-- be there right after the switch
function cardCallSink (card, profile)
  local speaker = profile.name:find ("Speaker") ~= nil
  for node in nodes_om:iterate {
    Constraint { "device.id", "=", tostring (card ["bound-id"]), type = "pw" },
    Constraint { "media.class", "=", "Audio/Sink", type = "pw-global" },
    Constraint { "device.profile.name", "#", "Voice Call:*", type = "pw" },
  } do
    if (node.properties ["device.profile.name"]:find ("Speaker") ~= nil) == speaker then
      return node
    end
  end
  return nil
end

-- the sink the call plays on is the default sink for the call
function setCallDefault (name)
  local metadata = metadata_om:lookup ()
  if not metadata then
    return
  end
  local value, cur = configuredSink (metadata)
  if cur == name then
    return	-- chosen by the user or set for this call already
  end
  if saved_default == nil then
    saved_default = { previous = value }
  end
  saved_default.ours = name
  saved_default.sent = true
  metadata:set (0, DEFAULT_SINK, "Spa:String:JSON", Json.Object { ["name"] = name }:get_data ())
end

ROUTES = "call.audio.routes"
ROUTE = "call.audio.route"
WANTED = "call.audio.route.wanted"

function publish (key, type, value)
  local metadata = metadata_om:lookup ()
  if metadata and published [key] ~= value then
    published [key] = value
    metadata:set (0, key, value and type, value)
  end
end

function forgetWanted ()
  wanted = nil
  local metadata = metadata_om:lookup ()
  if metadata and metadata:find (0, WANTED) then
    metadata:set (0, WANTED, nil, nil)
  end
end

-- the outputs of the call and the one in use, once the card is in a profile for calls
function publishRoutes (card, cur, bt)
  if not in_call then
    publish (ROUTES, nil, nil)
    publish (ROUTE, nil, nil)
    return
  end
  if not cur.name:find ("^Voice Call") then
    return
  end
  local routes = {}
  local wired = fallbackProfile (card)
  local wired_id = wired and wired.name:find ("Head") and "headset" or "earpiece"
  if wired then
    table.insert (routes, Json.Object { id = wired_id, name = "" })
  end
  for _, p in ipairs (enumProfiles (card)) do
    if p.name:find ("^Voice Call") and p.name:find ("Speaker") and p.available ~= "no" then
      table.insert (routes, Json.Object { id = "speaker", name = "" })
      break
    end
  end
  if bt then
    table.insert (routes, Json.Object { id = "bt", name = bt.properties ["device.description"] or "" })
  end
  publish (ROUTES, "Spa:String:JSON", Json.Array (routes):get_data ())
  publish (ROUTE, "Spa:String", cur.name == VERB and "bt" or
      cur.name:find ("Speaker") and "speaker" or wired_id)
end

-- the default sink of before the call, if ours is still set
function restoreDefault ()
  local saved = saved_default
  local metadata = metadata_om:lookup ()
  if not (saved and metadata) then
    saved_default = nil
    return
  end
  local _, cur = configuredSink (metadata)
  saved_default = nil
  if cur ~= saved.ours then
    return
  end
  log:info ("lisbon-bt-anruf: default sink of before the call")
  if saved.previous then
    metadata:set (0, DEFAULT_SINK, "Spa:String:JSON", saved.previous)
  else
    metadata:set (0, DEFAULT_SINK, nil, nil)
  end
end

-- port of a node by direction and channel (not the monitor ports of a sink)
function nodePort (node, dir, channel)
  return ports_om:lookup {
    Constraint { "node.id", "=", tostring (node ["bound-id"]), type = "pw-global" },
    Constraint { "port.direction", "=", dir, type = "pw-global" },
    Constraint { "audio.channel", "=", channel, type = "pw" },
    Constraint { "port.monitor", "!", "true", type = "pw" },
  }
end

function link (out_node, out_port, in_node, in_port)
  local l = Link ("link-factory", {
    ["link.output.node"] = out_node ["bound-id"],
    ["link.output.port"] = out_port ["bound-id"],
    ["link.input.node"] = in_node ["bound-id"],
    ["link.input.port"] = in_port ["bound-id"],
    ["object.linger"] = false,
  })
  l:activate (Feature.Proxy.BOUND, function (_, e)
    if e then
      log:warning ("lisbon-bt-anruf: link failed: " .. tostring (e))
    end
  end)
  return l
end

function stopLinks ()
  if links then
    log:info ("lisbon-bt-anruf: links off")
    links = nil	-- dropping the proxies destroys the links
  end
end

-- downlink: left channel of the card (both carry PCM 2 channel 1) to the Bluetooth sink; uplink: the
-- Bluetooth source to both channels of the card (channel 1 and 2 of PCM 2, as with the headset microphone)
function startLinks (card, bt)
  local card_sink = cardNode (card, "Audio/Sink")
  local card_source = cardNode (card, "Audio/Source")
  local bt_sink = deviceNode (bt, "Audio/Sink")
  local bt_source = deviceNode (bt, "Audio/Source")
  if not (card_sink and card_source and bt_sink and bt_source) then
    return	-- nodes not there yet, again when they appear
  end
  local p = {
    dl_out = nodePort (card_source, "out", "FL"),
    dl_in = nodePort (bt_sink, "in", "MONO"),
    ul_out = nodePort (bt_source, "out", "MONO"),
    ul_in_l = nodePort (card_sink, "in", "FL"),
    ul_in_r = nodePort (card_sink, "in", "FR"),
  }
  if not (p.dl_out and p.dl_in and p.ul_out and p.ul_in_l and p.ul_in_r) then
    return	-- ports not there yet
  end
  local key = ""
  for _, k in ipairs { "dl_out", "dl_in", "ul_out", "ul_in_l", "ul_in_r" } do
    key = key .. tostring (p [k] ["bound-id"]) .. "|"
  end
  if links and links.key == key then
    return
  end
  stopLinks ()
  log:info ("lisbon-bt-anruf: links " .. card_source.properties ["node.name"] .. " -> " ..
      bt_sink.properties ["node.name"] .. ", " .. bt_source.properties ["node.name"] .. " -> " ..
      card_sink.properties ["node.name"])
  links = {
    key = key,
    link (card_source, p.dl_out, bt_sink, p.dl_in),
    link (bt_source, p.ul_out, card_sink, p.ul_in_l),
    link (bt_source, p.ul_out, card_sink, p.ul_in_r),
  }
  setCallDefault (bt_sink.properties ["node.name"])
  if saved_default then
    saved_default.bt = bt_sink.properties ["node.name"]
  end
end

-- The call plays on the card while a Bluetooth device is connected: the default sink of before the call does not
-- exist in the "Voice Call" profiles, WirePlumber would take the Bluetooth sink instead.
function setCardDefault (card, profile)
  local sink = cardCallSink (card, profile)
  local metadata = metadata_om:lookup ()
  if not (sink and metadata) then
    return	-- not there yet, again when it appears
  end
  local _, cur = configuredSink (metadata)
  if saved_default and cur ~= saved_default.ours then
    return	-- the user chose another one during the call
  end
  setCallDefault (sink.properties ["node.name"])
end

function restoreBt ()
  for id, name in pairs (bt_restore) do
    local dev = devices_om:lookup { Constraint { "bound-id", "=", id, type = "gobject" } }
    if dev then
      local cur = currentProfile (dev)
      local p = findProfile (dev, name)
      if p and cur and cur.name ~= name then
        setProfile (dev, p)
      end
    end
  end
  bt_restore = {}
end

function evaluate ()
  pending = nil
  call_bt = nil
  local card = cardDevice ()
  if not card then
    return
  end
  local cur = currentProfile (card)
  if not cur then
    return
  end
  local bt, hp = btDevice ()
  local bt_connected = bt ~= nil
  publishRoutes (card, cur, bt)
  if wanted == "earpiece" or wanted == "headset" then
    bt = nil
  end

  if cur.name ~= VERB then
    stopLinks ()
    if in_call and bt and cur.name:find ("^Voice Call") and not cur.name:find ("Speaker") then
      setProfile (card, findProfile (card, VERB))
    elseif in_call and bt_connected then
      -- the volume keys are for the card
      if cur.name:find ("^Voice Call") then
        setCardDefault (card, cur)
      end
    elseif in_call then
      restoreDefault ()
    else
      restoreBt ()
      restoreDefault ()
    end
    return
  end

  -- the Bluetooth verb is active
  if not (in_call and bt) then
    stopLinks ()
    if in_call then
      local p = fallbackProfile (card)
      if p then
        setProfile (card, p)
      end
    end
    -- without a call the normal profile selection of WirePlumber takes the card back
    if not in_call then
      restoreBt ()
    end
    if not (in_call and bt_connected) then
      restoreDefault ()
    end
    return
  end

  local id = bt ["bound-id"]
  call_bt = id
  local bcur = currentProfile (bt)
  if bcur and not isHeadsetProfile (bcur) then
    if bt_restore [id] == nil then
      bt_restore [id] = bcur.name
    end
    stopLinks ()
    setProfile (bt, hp)
    return
  end
  startLinks (card, bt)
end

-- A call that was active when WirePlumber started can have been announced
-- before this script connected to "voice-call-start"; the plugin action
-- "get-active-calls" gives the current state (WirePlumber without it: false).
function activeCalls (plugin)
  local ok, n = pcall (plugin.call, plugin, "get-active-calls")
  return ok and type (n) == "number" and n > 0
end

function schedule ()
  if pending then
    return
  end
  pending = Core.timeout_add (DEBOUNCE_MS, function ()
    evaluate ()
    return false
  end)
end

SimpleEventHook {
  name = "device/lisbon-bt-anruf-keep-headset",
  before = "restore-profile@autoswitch-bluetooth-profile",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "autoswitch-bluez-a2dp-profile" },
    },
  },
  execute = function (event)
    if call_bt and tostring (event:get_data ("device-id")) == tostring (call_bt) then
      log:info ("lisbon-bt-anruf: device " .. tostring (call_bt) .. " stays in the hands-free profile")
      event:stop_processing ()
    end
  end
}:register ()

devices_om:connect ("object-added", function (_, dev)
  if dev.properties ["device.api"] == "bluez5" then
    bt_seq = bt_seq + 1
    bt_order [dev ["bound-id"]] = bt_seq
    forgetWanted ()	-- a device connected during the call takes it
  end
  dev:connect ("params-changed", function (_, id)
    if id == "Profile" or id == "EnumProfile" then
      schedule ()
    end
  end)
  schedule ()
end)
devices_om:connect ("object-removed", function (_, dev)
  bt_order [dev ["bound-id"]] = nil
  bt_restore [dev ["bound-id"]] = nil
  schedule ()
end)
metadata_om:connect ("object-added", function (_, metadata)
  -- what an earlier run of this script left
  published = {}
  if not in_call then
    for _, key in ipairs { ROUTES, ROUTE, WANTED } do
      if metadata:find (0, key) then
        metadata:set (0, key, nil, nil)
      end
    end
  end
  metadata:connect ("changed", function (_, subject, key, _, value)
    if subject == 0 and key == WANTED and value ~= wanted then
      wanted = value
      schedule ()
    elseif subject == 0 and key == DEFAULT_SINK and saved_default and saved_default.sent and
        value and Json.Raw (value):parse ().name == saved_default.ours then
      saved_default.sent = false
    end
  end)
  schedule ()
end)
nodes_om:connect ("object-added", function () schedule () end)
nodes_om:connect ("object-removed", function () schedule () end)
ports_om:connect ("object-added", function () schedule () end)

mm = Plugin.find ("modem-manager")
in_call = activeCalls (mm)
mm:connect ("voice-call-start", function ()
  in_call = true
  forgetWanted ()	-- each call starts with the default output
  schedule ()
end)
mm:connect ("voice-call-stop", function ()
  in_call = false
  forgetWanted ()
  schedule ()
end)

devices_om:activate ()
nodes_om:activate ()
ports_om:activate ()
metadata_om:activate ()
