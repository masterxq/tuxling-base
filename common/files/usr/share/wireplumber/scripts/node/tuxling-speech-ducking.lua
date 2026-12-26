-- SPDX-License-Identifier: GPL-3.0-or-later
--
-- Priority of speech over music and of calls over speech, by the role of the
-- streams (media.role):
--  - While a stream with a speaking role plays, streams with a media role, or
--    none, on the same output fade to linking.role-based.duck-level and come
--    back afterwards. Streams on another output are left alone: a connected
--    car has outputs of its own for guidance and music and lowers the music
--    itself.
--  - During a call (of the modem, or of an application that records with the
--    role Communication) speaking streams are silent, to their end. Not those
--    on an output of a car (linauto.*): there the car decides.
-- Only streams that run count, not paused ones that keep their stream open.
--
-- WirePlumber's own policy for roles does the same with a loopback sink per
-- role, which every stream would have to go through and which volume controls
-- list as outputs. Here the streams stay where they are.
--
-- The level is set as "softVolumes" of the stream: applied by the stream
-- instead of the volume the user set, which stays as it is, both for volume
-- controls and in the state WirePlumber stores.

log = Log.open_topic ("s-node")
cutils = require ("common-utils")

SPEECH = { Navigation = true, Assistant = true, Accessibility = true }
-- Roles of music and the like; streams without a role count as such. The
-- names of PulseAudio are lower case.
MEDIA = { music = true, movie = true, video = true, game = true, multimedia = true, production = true }

STEP_MS = 20
FADE_OUT_MS = 240
FADE_IN_MS = 1000
-- Announcements close to each other: the music stays down in between.
HOLD_MS = 600

modem_call = false
hold = nil		-- timer after the end of the speech
fading = nil		-- timer of the fades
ducked = {}		-- streams lowered: bound-id -> { node, level, goal, volumes, mute }
silenced = {}		-- speaking streams silent for the rest of their life

nodes_om = ObjectManager {
  Interest {
    type = "node",
    Constraint { "media.class", "=", "Stream/Output/Audio", type = "pw-global" },
    Constraint { "stream.monitor", "!", "true", type = "pw" },
    Constraint { "node.link-group", "-", type = "pw" },
  }
}
calls_om = ObjectManager {
  Interest {
    type = "node",
    Constraint { "media.class", "=", "Stream/Input/Audio", type = "pw-global" },
    Constraint { "media.role", "=", "Communication", type = "pw" },
    Constraint { "node.link-group", "-", type = "pw" },
  }
}
links_om = ObjectManager { Interest { type = "link" } }
cars_om = ObjectManager {
  Interest {
    type = "node",
    Constraint { "media.class", "=", "Audio/Sink", type = "pw-global" },
    Constraint { "node.name", "matches", "linauto.*", type = "pw-global" },
  }
}

function isSpeech (node)
  return SPEECH [node.properties ["media.role"]] == true
end

function isMedia (node)
  local role = node.properties ["media.role"]
  return role == nil or MEDIA [role:lower ()] == true
end

function isRunning (node)
  return node.state == "running"
end

function inCall ()
  if modem_call then
    return true
  end
  for node in calls_om:iterate () do
    if isRunning (node) then
      return true
    end
  end
  return false
end

-- outputs a stream is linked to: set of bound ids
function outputs (node)
  local set = {}
  for link in links_om:iterate {
    Constraint { "link.output.node", "=", tostring (node ["bound-id"]), type = "pw-global" },
  } do
    set [link.properties ["link.input.node"]] = true
  end
  return set
end

-- volumes and mute as the user or the application set them
function readVolumes (node)
  for p in node:iterate_params ("Props") do
    local props = cutils.parseParam (p, "Props")
    if props and props.channelVolumes and #props.channelVolumes > 0 then
      return props.channelVolumes, props.mute == true
    end
  end
  return nil
end

function setLevel (node, volumes, mute, level)
  local soft = { "Spa:Float" }
  for _, v in ipairs (volumes) do
    table.insert (soft, v * level)
  end
  node:set_param ("Props", Pod.Object {
    "Spa:Pod:Object:Param:Props", "Props",
    softVolumes = Pod.Array (soft),
    softMute = mute,
  })
end

function fadeStep ()
  local floor = Settings.get_float ("linking.role-based.duck-level")
  local busy = false
  for id, d in pairs (ducked) do
    if d.level ~= d.goal then
      -- even steps in dB
      local down = d.goal < 1.0
      local factor = floor ^ (STEP_MS / (down and FADE_OUT_MS or FADE_IN_MS))
      d.level = down and math.max (d.goal, d.level * factor) or math.min (d.goal, d.level / factor)
      setLevel (d.node, d.volumes, d.mute, d.level)
    end
    if d.level ~= d.goal then
      busy = true
    elseif d.goal == 1.0 then
      ducked [id] = nil
    end
  end
  if not busy then
    fading = nil
  end
  return busy
end

function fade ()
  if not fading then
    fading = Core.timeout_add (STEP_MS, fadeStep)
  end
end

function evaluate ()
  local call = inCall ()
  local busy = {}		-- outputs with audible speech
  local speaking = false
  for node in nodes_om:iterate () do
    if isSpeech (node) and isRunning (node) then
      local id = node ["bound-id"]
      local targets = outputs (node)
      -- without a link nothing is heard yet
      local at_phone = false
      for output, _ in pairs (targets) do
        at_phone = at_phone or cars_om:lookup { Constraint { "bound-id", "=", tonumber (output), type = "gobject" } } == nil
      end
      if call and at_phone and not silenced [id] then
        local volumes = readVolumes (node)
        if volumes then
          log:info (node, "tuxling-speech-ducking: silent during a call")
          silenced [id] = true
          setLevel (node, volumes, true, 0.0)
        end
      end
      if not silenced [id] then
        speaking = true
        for output, _ in pairs (targets) do
          busy [output] = true
        end
      end
    end
  end

  if speaking and hold then
    hold:destroy ()
    hold = nil
  end
  if not speaking then
    if next (ducked) and not hold then
      hold = Core.timeout_add (HOLD_MS, function ()
        hold = nil
        for _, d in pairs (ducked) do
          d.goal = 1.0
        end
        fade ()
        return false
      end)
    end
    return
  end

  local floor = Settings.get_float ("linking.role-based.duck-level")
  for node in nodes_om:iterate () do
    if isMedia (node) and isRunning (node) then
      local id = node ["bound-id"]
      local shared = false
      for output, _ in pairs (outputs (node)) do
        shared = shared or busy [output] == true
      end
      if shared and not ducked [id] then
        local volumes, mute = readVolumes (node)
        if volumes then
          log:info (node, "tuxling-speech-ducking: " .. tostring (node.properties ["node.name"]) .. " quieter")
          ducked [id] = { node = node, level = 1.0, goal = floor, volumes = volumes, mute = mute }
        end
      elseif ducked [id] then
        ducked [id].goal = shared and floor or 1.0
      end
    end
  end
  fade ()
end

-- The user or the application changed the volume meanwhile: that ends the
-- soft volume, set it anew from the new one.
function volumeChanged (node)
  local d = ducked [node ["bound-id"]]
  if not d then
    return
  end
  local volumes, mute = readVolumes (node)
  if not volumes then
    return
  end
  local same = mute == d.mute and #volumes == #d.volumes
  for i, v in ipairs (volumes) do
    same = same and math.abs (v - (d.volumes [i] or -1)) < 0.0001
  end
  if not same then
    d.volumes, d.mute = volumes, mute
    setLevel (node, volumes, mute, d.level)
  end
end

nodes_om:connect ("object-added", function (_, node)
  node:connect ("state-changed", evaluate)
  node:connect ("params-changed", function (n, id)
    if id == "Props" then
      volumeChanged (n)
    end
  end)
  evaluate ()
end)
nodes_om:connect ("object-removed", function (_, node)
  ducked [node ["bound-id"]] = nil
  silenced [node ["bound-id"]] = nil
  evaluate ()
end)
nodes_om:connect ("installed", function ()
  -- WirePlumber ended while music was lowered: it would stay so.
  for node in nodes_om:iterate () do
    if isMedia (node) and not ducked [node ["bound-id"]] then
      local volumes, mute = readVolumes (node)
      if volumes then
        setLevel (node, volumes, mute, 1.0)
      end
    end
  end
end)
calls_om:connect ("object-added", function (_, node)
  node:connect ("state-changed", evaluate)
  evaluate ()
end)
-- a stream runs before or after its links are there
links_om:connect ("object-added", evaluate)

mm = Plugin.find ("modem-manager")
if mm then
  local ok, n = pcall (mm.call, mm, "get-active-calls")
  modem_call = ok and type (n) == "number" and n > 0
  mm:connect ("voice-call-start", function ()
    modem_call = true
    evaluate ()
  end)
  mm:connect ("voice-call-stop", function ()
    modem_call = false
  end)
end

links_om:activate ()
cars_om:activate ()
calls_om:activate ()
nodes_om:activate ()
