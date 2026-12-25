-- What the phone tells, for the radio's interface and the instrument cluster: "HOOK car" of control.c.
-- SPDX-License-Identifier: GPL-2.0-or-later
-- Reads a line, does what it says, answers "done". The lines are told again when the radio may have written over ours.
local service = require "service"
local HMI, MANAGER = "com.harman.service.HMIGateWay", "com.harman.service.AudioManager"
local CLUSTER, CONFIG = "com.harman.service.ClusterRepetition", "com.harman.service.VehicleConfig"
local OURS = "audioApp1"                        -- as in radio.lua

local function ask(name, method, what)
    local ok, r = pcall(service.invoke, name, method, what or {}, 3000)
    return ok and type(r) == "table" and r or {}
end

-- For the interface: a request "androidAuto", if it knows it. The stock one does not, and nobody answers
local function show(what)
    pcall(service.asyncInvoke, HMI, "androidAuto", what)
end

local vehicle = ask(CONFIG, "getProperties", {props = {"modelYear", "vehicleLine"}})
local year = tonumber(vehicle.modelYear) or 0

-- The radio tells the cluster what plays, as four lines: the source first, and since model year 2016 the artist and the
-- title next. They are lines 1 to 4 of its text display; the rest is as wide as it is there. An empty line has no text
local function cluster(line, text)
    ask(CLUSTER, "sendRepetition", {state = line, text = text ~= "" and text or nil})
    os.sleep(0.06)                              -- faster, and that service loses some
end

local song
local function to_cluster()
    if not song or ask(MANAGER, "getAudioSource").source ~= OURS or ask(MANAGER, "getUserMuteStatus").state == "on" then
        return                                  -- the lines belong to another source, or say that the sound is off
    end
    local lines = {"Android Auto", song.album, song.title, song.artist}
    if year >= 16 then lines = {"Android Auto", song.artist, song.title, song.album} end
    for i, text in ipairs(lines) do cluster(i, text) end
end

local does = {}

function does.title(title, artist, album, app, list, length)
    song = {title = title, artist = artist, album = album, app = app, list = list, length = tonumber(length)}
    show {song = song}
    to_cluster()
end

function does.play(state, seconds)
    show {play = {state = state, seconds = tonumber(seconds)}}
end

for line in io.lines() do
    local words = {}
    for word in (line .. "\t"):gmatch("([^\t]*)\t") do words[#words + 1] = word end
    local ok, problem = pcall(does[words[1]] or print, unpack(words, 2))
    if not ok then io.stderr:write("car.lua: ", words[1], ": ", tostring(problem), "\n") end
    io.stdout:write("done\n")
    io.stdout:flush()
end
