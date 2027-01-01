-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- The speech of a modem call through a Bluetooth headset or hands-free set.
--
-- The sound card has a verb "Voice Call Bluetooth" next to the verb "Voice
-- Call" for the receiver, loudspeaker and wired headset. How the speech gets
-- to the Bluetooth device depends on the phone (argument "path"):
--  - "links" (default): the sink of the verb takes the uplink to the modem, its
--    source gives the downlink from the modem; both are linked with the nodes
--    of the Bluetooth device.
--  - "offload": the verb connects the modem with the Bluetooth chip in
--    hardware, the script only holds the voice link of the Bluetooth device up
--    (bluetoothOffloadActive). The rate in hardware is the one of the codec on
--    the air: mSBC takes the verb above, CVSD "Voice Call Bluetooth
--    Narrowband".
-- This script
--  - selects that verb while a call is active, a Bluetooth device with a
--    hands-free profile is connected and the call does not use the
--    loudspeaker (the loudspeaker of the call UI selects a "Voice Call"
--    profile with the speaker; turning it off again comes back here),
--  - switches the Bluetooth device to its hands-free profile for the call and
--    back to the profile it had before,
--  - connects the call with the Bluetooth device (links directly between the
--    nodes, no loopback in between, or the voice link) and makes the Bluetooth device the default sink, so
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

args = ...
args = args and args:parse () or {}
offload = args.path == "offload"

VERB = "Voice Call Bluetooth"
VERB_NARROWBAND = "Voice Call Bluetooth Narrowband"
DEBOUNCE_MS = 100

in_call = false
links = nil		-- connection of the call: links { key, ... } or voice link { key, device = bound-id }
bt_restore = {}		-- bluez device bound-id -> profile name before the call, "" = the best one for music
bt_new = {}		-- bluez device bound-id -> connected during a call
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
  log:info (dev, "tuxling-bt-modem-call: profile " .. profile.name)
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

function isBtVerb (name)
  return name == VERB or name == VERB_NARROWBAND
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
    if p.name:find ("^Voice Call") and not isBtVerb (p.name) and not p.name:find ("Speaker") and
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
  publish (ROUTE, "Spa:String", isBtVerb (cur.name) and "bt" or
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
  log:info ("tuxling-bt-modem-call: default sink of before the call")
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
      log:warning ("tuxling-bt-modem-call: link failed: " .. tostring (e))
    end
  end)
  return l
end

function setVoiceLink (dev, active)
  dev:set_params ("Props", Pod.Object {
    "Spa:Pod:Object:Param:Props", "Props", bluetoothOffloadActive = active
  })
end

-- an application can still use the voice link after the call
function voiceLinkUsed (dev)
  for node in nodes_om:iterate {
    Constraint { "device.id", "=", tostring (dev ["bound-id"]), type = "pw" },
    Constraint { "api.bluez5.profile", "#", "headset-head-unit*", type = "pw" },
  } do
    if node.state == "running" then
      return true
    end
  end
  return false
end

function stopLinks ()
  if links and links.device then
    local dev = devices_om:lookup { Constraint { "bound-id", "=", links.device, type = "gobject" } }
    links = nil
    if dev and not voiceLinkUsed (dev) then
      log:info (dev, "tuxling-bt-modem-call: voice link off")
      setVoiceLink (dev, false)
    end
  elseif links then
    log:info ("tuxling-bt-modem-call: links off")
    links = nil	-- dropping the proxies destroys the links
  end
end

-- the verb of the codec, then the voice link
function startOffload (card, cur, bt)
  local bt_sink = deviceNode (bt, "Audio/Sink")
  if not bt_sink then
    return	-- not there yet, again when it appears
  end
  local verb = findProfile (card, bt_sink.properties ["api.bluez5.codec"] == "cvsd" and VERB_NARROWBAND or VERB)
  if verb and cur.name ~= verb.name then
    setProfile (card, verb)
    return
  end
  -- a change of the codec makes new nodes and takes the voice link down
  local key = tostring (bt_sink ["bound-id"])
  if links and links.key == key then
    return
  end
  log:info (bt, "tuxling-bt-modem-call: voice link on")
  links = { key = key, device = bt ["bound-id"] }
  setVoiceLink (bt, true)
  setCallDefault (bt_sink.properties ["node.name"])
  if saved_default then
    saved_default.bt = bt_sink.properties ["node.name"]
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
  log:info ("tuxling-bt-modem-call: links " .. card_source.properties ["node.name"] .. " -> " ..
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

function musicProfile (dev)
  local best = nil
  for _, p in ipairs (enumProfiles (dev)) do
    if p.name ~= "off" and not isHeadsetProfile (p) and p.available ~= "no" and
        (best == nil or p.priority > best.priority) then
      best = p
    end
  end
  return best
end

function restoreBt ()
  for id, name in pairs (bt_restore) do
    local dev = devices_om:lookup { Constraint { "bound-id", "=", id, type = "gobject" } }
    if dev then
      local cur = currentProfile (dev)
      local p = name == "" and musicProfile (dev) or findProfile (dev, name)
      if p and cur and cur.name ~= p.name then
        setProfile (dev, p)
      end
    end
  end
  bt_restore = {}
  bt_new = {}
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

  if not isBtVerb (cur.name) then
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
  if bt_new [id] and bt_restore [id] == nil then
    bt_restore [id] = ""	-- it came up with the hands-free profile because of the call
  end
  if offload then
    startOffload (card, cur, bt)
  else
    startLinks (card, bt)
  end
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
  name = "device/tuxling-bt-modem-call-keep-headset",
  before = "restore-profile@autoswitch-bluetooth-profile",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "autoswitch-bluez-a2dp-profile" },
    },
  },
  execute = function (event)
    if call_bt and tostring (event:get_data ("device-id")) == tostring (call_bt) then
      log:info ("tuxling-bt-modem-call: device " .. tostring (call_bt) .. " stays in the hands-free profile")
      event:stop_processing ()
    end
  end
}:register ()

-- a sound of an application on the Bluetooth device ends: the call still needs the voice link
SimpleEventHook {
  name = "device/tuxling-bt-modem-call-keep-voice-link",
  after = "monitor/bluez/set-offload-active",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "node-state-changed" },
      Constraint { "api.bluez5.profile", "#", "headset-head-unit*" },
      Constraint { "device.id", "+" },
    },
  },
  execute = function (event)
    if links and links.device and
        event:get_subject ().properties ["device.id"] == tostring (links.device) then
      local dev = devices_om:lookup { Constraint { "bound-id", "=", links.device, type = "gobject" } }
      if dev then
        setVoiceLink (dev, true)
      end
    end
  end
}:register ()

devices_om:connect ("object-added", function (_, dev)
  if dev.properties ["device.api"] == "bluez5" then
    bt_seq = bt_seq + 1
    bt_order [dev ["bound-id"]] = bt_seq
    bt_new [dev ["bound-id"]] = in_call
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
  bt_new [dev ["bound-id"]] = nil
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
