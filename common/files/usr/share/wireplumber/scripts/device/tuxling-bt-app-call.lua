-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- Calls of applications (streams with the role "Communication", as a VoIP
-- client opens them) through a connected Bluetooth hands-free device.
--
-- WirePlumber switches a headset to its hands-free profile when a capture
-- stream is linked to its source (autoswitch-bluetooth-profile.lua). That
-- needs the headset to be the default source. It is not
--  - while another output is the configured default (a car connection plays
--    the media over its cable, the calls belong to the hands-free unit of the
--    car all the same),
--  - for a device that shows no source outside its hands-free profile (a car
--    that offers only hands-free while the cable carries the media).
-- This script covers those cases. While an application records with the role
-- "Communication", no modem call is active and a Bluetooth device with a
-- hands-free profile is connected, it
--  - switches a device without a source to its hands-free profile and back
--    to the profile it had when the call ends,
--  - sends the capture streams of the call to the source of the device and
--    the playback streams with the role "Communication" to its sink (stream
--    targets in the default metadata), and takes the targets back afterwards.
-- Streams that are at the device anyway (it is the default) and streams with
-- a target somebody else set are left alone, so a headset used as the default
-- device behaves as without this script. Modem calls are not handled here.

log = Log.open_topic ("s-device")
cutils = require ("common-utils")

DEBOUNCE_MS = 100
ROLE = "Communication"

modem_call = false
targets = {}		-- stream bound-id -> object.serial we set as its target
restore = nil		-- { device = bound-id, profile = name } profile before the call
pending = nil

devices_om = ObjectManager {
  Interest { type = "device", Constraint { "device.api", "=", "bluez5" } }
}
nodes_om = ObjectManager { Interest { type = "node" } }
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
  log:info (dev, "tuxling-bt-app-call: profile " .. profile.name)
  dev:set_params ("Profile", Pod.Object {
    "Spa:Pod:Object:Param:Profile", "Profile",
    index = profile.index,
    save = false,
  })
end

function isHeadsetProfile (p)
  return p.name:find ("^headset%-head%-unit") ~= nil
end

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

-- streams of a call: role "Communication", not the internal streams of loopbacks and filters
function callStreams (class)
  local list = {}
  for node in nodes_om:iterate {
    Constraint { "media.class", "=", class, type = "pw-global" },
    Constraint { "media.role", "=", ROLE, type = "pw" },
    Constraint { "stream.monitor", "!", "true", type = "pw" },
    Constraint { "node.link-group", "-", type = "pw" },
  } do
    table.insert (list, node)
  end
  return list
end

-- node of a device the streams of applications link to; the source WirePlumber shows for a device with music
-- and hands-free profiles is a loopback in front of the real one
function deviceNode (dev, class)
  local found = nil
  for node in nodes_om:iterate {
    Constraint { "device.id", "=", tostring (dev ["bound-id"]), type = "pw" },
    Constraint { "media.class", "=", class, type = "pw-global" },
  } do
    if node.properties ["bluez5.loopback"] == "true" then
      return node
    end
    found = found or node
  end
  return found
end

function defaultName (metadata, key)
  local value = metadata:find (0, key)
  return value and Json.Raw (value):parse ().name
end

-- the device of the call: the one whose profile we switched, else the one of the default sink or source, else
-- any with a hands-free profile
function callDevice (metadata)
  local names = { defaultName (metadata, "default.audio.sink"), defaultName (metadata, "default.audio.source") }
  local found, found_hp, found_rank = nil, nil, -1
  for dev in devices_om:iterate () do
    local hp = headsetProfile (dev)
    if hp then
      local rank = 0
      if restore and restore.device == dev ["bound-id"] then
        rank = 2
      else
        for _, class in ipairs { "Audio/Sink", "Audio/Source" } do
          local node = deviceNode (dev, class)
          for _, name in pairs (names) do
            if node and node.properties ["node.name"] == name then
              rank = 1
            end
          end
        end
      end
      if rank > found_rank then
        found, found_hp, found_rank = dev, hp, rank
      end
    end
  end
  return found, found_hp
end

function setTarget (metadata, stream, node, default_key)
  local id = stream ["bound-id"]
  local serial = tostring (node.properties ["object.serial"])
  if targets [id] == serial then
    return
  end
  if targets [id] == nil then
    if metadata:find (id, "target.object") or metadata:find (id, "target.node") then
      return	-- somebody chose a device for this stream
    end
    if defaultName (metadata, default_key) == node.properties ["node.name"] then
      return	-- goes there anyway
    end
  end
  log:info (stream, "tuxling-bt-app-call: " .. tostring (stream.properties ["node.name"]) .. " to " ..
      tostring (node.properties ["node.name"]))
  targets [id] = serial
  metadata:set (id, "target.object", "Spa:Id", serial)
end

function clearTargets (metadata)
  for id, serial in pairs (targets) do
    -- only if the target is still ours
    if metadata and metadata:find (id, "target.object") == serial then
      metadata:set (id, "target.object", nil, nil)
    end
  end
  targets = {}
end

function restoreProfile ()
  local r = restore
  restore = nil
  if not r then
    return
  end
  local dev = devices_om:lookup { Constraint { "bound-id", "=", r.device, type = "gobject" } }
  if not dev then
    return
  end
  local cur = currentProfile (dev)
  for _, p in ipairs (enumProfiles (dev)) do
    if p.name == r.profile and cur and cur.name ~= p.name then
      setProfile (dev, p)
    end
  end
end

function evaluate ()
  pending = nil
  local metadata = metadata_om:lookup ()
  if not metadata then
    return
  end
  local captures = callStreams ("Stream/Input/Audio")
  local dev, hp = nil, nil
  if #captures > 0 and not modem_call then
    dev, hp = callDevice (metadata)
  end
  if not dev then
    clearTargets (metadata)
    restoreProfile ()
    return
  end

  -- targets of streams that are gone
  local alive = {}
  for _, class in ipairs { "Stream/Input/Audio", "Stream/Output/Audio" } do
    for _, s in ipairs (callStreams (class)) do
      alive [s ["bound-id"]] = true
    end
  end
  for id, _ in pairs (targets) do
    if not alive [id] then
      targets [id] = nil
    end
  end

  local source = deviceNode (dev, "Audio/Source")
  if not source then
    -- no source outside the hands-free profile: switch, the nodes come then
    local cur = currentProfile (dev)
    if cur and not isHeadsetProfile (cur) then
      if restore == nil then
        restore = { device = dev ["bound-id"], profile = cur.name }
      end
      setProfile (dev, hp)
    end
    return
  end
  for _, s in ipairs (captures) do
    setTarget (metadata, s, source, "default.audio.source")
  end
  local sink = deviceNode (dev, "Audio/Sink")
  if sink then
    for _, s in ipairs (callStreams ("Stream/Output/Audio")) do
      setTarget (metadata, s, sink, "default.audio.sink")
    end
  end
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

function activeCalls (plugin)
  local ok, n = pcall (plugin.call, plugin, "get-active-calls")
  return ok and type (n) == "number" and n > 0
end

devices_om:connect ("object-added", function (_, dev)
  dev:connect ("params-changed", function (_, id)
    if id == "Profile" or id == "EnumProfile" then
      schedule ()
    end
  end)
  schedule ()
end)
devices_om:connect ("object-removed", function (_, dev)
  if restore and restore.device == dev ["bound-id"] then
    restore = nil
  end
  schedule ()
end)
nodes_om:connect ("object-added", function () schedule () end)
nodes_om:connect ("object-removed", function () schedule () end)

mm = Plugin.find ("modem-manager")
if mm then
  modem_call = activeCalls (mm)
  mm:connect ("voice-call-start", function ()
    modem_call = true
    schedule ()
  end)
  mm:connect ("voice-call-stop", function ()
    modem_call = false
    schedule ()
  end)
end

devices_om:activate ()
nodes_om:activate ()
metadata_om:activate ()
