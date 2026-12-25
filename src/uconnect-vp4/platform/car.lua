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

-- For the interface: a request "smartphone", if it knows it. The stock one does not, and nobody answers
local function show(what)
    what.phone = os.getenv("PHONE") or "android"
    pcall(service.asyncInvoke, HMI, "smartphone", what)
end

local vehicle
for _ = 1, 4 do                                 -- after a cold start it may not know the car yet
    vehicle = ask(CONFIG, "getProperties", {props = {"modelYear", "vehicleLine", "phoneInfoInClusterPresent"}})
    if vehicle.modelYear then break end
    os.sleep(1)
end
local year = tonumber(vehicle.modelYear) or 0

-- The radio tells the cluster what plays, as four lines: the source first, and since model year 2016 the artist and the
-- title next. They are lines 1 to 4 of its text display; the rest is as wide as it is there. An empty line has no text
local function cluster(line, text)
    ask(CLUSTER, "sendRepetition", {state = line, text = text ~= "" and text or nil})
    os.sleep(0.06)                              -- faster, and that service loses some
end

local NAME = os.getenv("PHONE") == "apple" and "CarPlay" or "Android Auto"
local song
local function to_cluster()
    if not song or ask(MANAGER, "getAudioSource").source ~= OURS or ask(MANAGER, "getUserMuteStatus").state == "on" then
        return                                  -- the lines belong to another source, or say that the sound is off
    end
    local lines = {NAME, song.album, song.title, song.artist}
    if year >= 16 then lines = {NAME, song.artist, song.title, song.album} end
    for i, text in ipairs(lines) do cluster(i, text) end
end

-- ---- the way ----
-- The radio's own navigation tells the cluster by CAN: canservice packs the fields that are written to /pps/can/send. The
-- fields, their order and the numbers below are those that it uses. Which cars show them is not known
local can = io.open("/pps/can/send", "w")
local function send(fields)
    if can then can:write(fields); can:flush() end
end

local AHEAD, REROUTING, DESTINATION = 9, 16, 15
local arrows = {
    left = {turn = 1, slight = 3, sharp = 5, keep = 7, fork = 7, merge = 3, uturn = 10, offramp = 11, onramp = 3},
    right = {turn = 2, slight = 4, sharp = 6, keep = 8, fork = 8, merge = 4, uturn = 28, offramp = 12, onramp = 4}
}
-- Circles by the angle between the ways in and out, in steps of 45 degrees up to the way back
local circles = {ccw = {25, 21, 23, 19, 24, 22, 26, 20}, cw = {43, 39, 41, 36, 40, 38, 42, 37}}
if year >= 15 and not (year == 15 and tonumber(vehicle.vehicleLine) == 0x52) then
    AHEAD = 56
else                                            -- older clusters have fewer pictures
    arrows.left.slight, arrows.right.slight = 11, 12
    arrows.left.merge, arrows.right.merge, arrows.left.onramp, arrows.right.onramp = 11, 12, 11, 12
    circles.cw = {26, 22, 24, 19, 23, 21, 25, 20}
end

local function arrow(kind, side, angle)
    if kind == "destination" then return DESTINATION end
    if kind == "roundabout" then
        local eighth = angle == 0 and 4 or math.max(1, math.floor(angle / 45 + 0.5))    -- not known: straight on
        return circles[side == "cw" and "cw" or "ccw"][eighth]
    end
    if kind == "straight" then return AHEAD end
    return (arrows[side] or {})[kind] or 9
end

-- At most 27 characters in groups of 3 with time between them, as numbers of UTF-16, the last of a group first
local iconv = require "iconv"
local utf16 = iconv.new("UTF-16BE", "UTF-8")
local function road(text)
    local wide, codes = utf16:iconv(text), {}
    for i = 1, math.min(#(wide or ""), 54), 2 do codes[#codes + 1] = wide:sub(i, i + 1) end
    while #codes < 8 do codes[#codes + 1] = "\0 " end
    local groups = math.ceil(#codes / 3)
    for g = 1, groups do
        local hex = ""
        for i = 3 * g, 3 * g - 2, -1 do
            local high, low = (codes[i] or "\0\0"):byte(1, 2)
            hex = hex .. ("%02X%02X"):format(low, high)
        end
        send(("NAV_GrpNum::%d\nNAV_GrpTyp::0x01\nNAV_HiGrpMark::%d\nNAV_TEXT::0x%s\n"):format(groups - g, g == 1 and 1 or 0, hex))
        os.sleep(0.03)
    end
end

local NONE = "DIST_TO_TURN::0\nUNITS::0\nNAV_ARROW::0\n"
local units = {mi = 1, ft = 2, km = 3, m = 4, yd = 5}
-- What the cluster shows now
local guiding, shown, far, goal = false, "", "", ""
local who                                       -- shows the way: "phone", "radio" or "nobody"

local function distance(thousandths, unit)
    if not guiding or shown == "" then return end
    local now = ("DIST_TO_TURN::%d\nUNITS::%d\n"):format(math.min(thousandths / 100, 65535), units[unit] or 0)
    if now ~= far then far = now; send(now) end
end

local function turn(code, text)                 -- nil: none
    if not guiding then return end
    local now = code and code .. " " .. text or ""
    if now == shown then return end
    if shown ~= "" then send(NONE .. "TURN_COMP::1\nT_BY_T_ON::0\n") end
    shown, far = now, ""
    if code then
        send(("NAV_ARROW::%d\nT_BY_T_ON::1\nTURN_COMP::0\n"):format(code))
        road(text)
    end
end

local function guide(on)
    if on == guiding or on and who == "radio" then return end
    guiding, shown, far, goal = on, "", "", ""
    send(on and "NAV_GUIDANCE_MD::1\n" or
        NONE .. "TURN_COMP::0\nT_BY_T_ON::0\nNAV_GUIDANCE_MD::0\nDIST_UNITS::0\nDIST_TO_DEST::0\nRemTmHours::0\nRemTmMinutes::0\n")
end

-- ---- calls ----
-- While the radio has the call over Bluetooth it does all this itself. Otherwise the call is heard at the phone, and the radio only keeps quiet
local MIXER, quiet = "com.harman.service.AudioMixerManager", nil
local function keep_quiet(on)
    if on == quiet then return end
    quiet = nil                                 -- not known, if nobody answers: a radio that is not released stays silent
    for _ = 1, 2 do
        local ok, r = pcall(service.invoke, MIXER, (on and "request" or "release") .. "InformationSource", {source = "phone"}, 3000)
        if ok and r then quiet = on; return end
    end
end

-- Lines 5 to 8 of the cluster's text display, if the car has them. The radio's own words are in the language of the driver
local with_phone, called = tostring(vehicle.phoneInfoInClusterPresent) == "true", {"", "", "", ""}
local function call_to_cluster(lines)
    for i = 1, 4 do
        if with_phone and lines[i] ~= called[i] then cluster(4 + i, lines[i]) end
    end
    called = lines
end

local does = {}

-- yes, no: our page opens, and goes again if it had opened for this. leave: it goes in any case. here: it is there already
function does.voice(on)
    if on == "leave" then show {voice = false, leave = true} elseif on ~= "here" then show {voice = on == "yes"} end
end
function does.battery(percent) show {battery = tonumber(percent)} end

function does.call(state, name, number, kind, seconds, where)
    show {call = {state = state, name = name, number = number, type = kind, seconds = tonumber(seconds), where = where}}
    local who, busy = name ~= "" and name or number, where == "phone" and state ~= "none" and state ~= "hold"
    keep_quiet(busy)
    if not busy then call_to_cluster {"", "", "", ""}
    elseif year >= 16 then call_to_cluster {state == "incoming" and "Incoming call" or "Call active", who, "", ""}
    elseif state == "incoming" then call_to_cluster {"Phone", "", "Incoming call", who}
    else call_to_cluster {"Phone", ("%d:%02d"):format(math.floor(seconds / 60), seconds % 60), "Call active with", who} end
end

function does.focus(now)
    if now == who then return end                       -- told again
    local before = who
    who = now
    if who == "phone" then
        ask(HMI, "stopGuidance")
        if before == "radio" then io.stdout:write("again\n") end    -- what the phone told meanwhile was not shown
    elseif who == "radio" then guiding = false end      -- the cluster belongs to it now: not a word more
end

function does.guide(state)
    show {guide = state}
    guide(state ~= "off")
    if state == "rerouting" then turn(REROUTING, "") end
end

function does.turn(kind, side, angle, exit, text)
    show {step = {kind = kind, side = side, angle = tonumber(angle), exit = tonumber(exit), road = text}}
    if kind ~= "" then turn(arrow(kind, side, tonumber(angle)), text)
    elseif not shown:find("^" .. REROUTING .. " ") then turn() end
end

function does.distance(thousandths, unit, seconds)
    show {distance = {thousandths = tonumber(thousandths), unit = unit, seconds = tonumber(seconds)}}
    if unit ~= "" then distance(tonumber(thousandths), unit) end
end

function does.goal(thousandths, unit, seconds, arrival, address, at)
    show {goal = {thousandths = tonumber(thousandths), unit = unit, seconds = tonumber(seconds), arrival = arrival,
        address = address, road = at}}
    if not guiding or unit == "" then return end
    local minutes = math.floor(tonumber(seconds) / 60)
    local now = ("DIST_UNITS::%d\nDIST_TO_DEST::%d\nRemTmHours::%d\nRemTmMinutes::%d\n"):format(units[unit],
        math.min(math.floor(tonumber(thousandths) / 1000), 65535), math.min(math.floor(minutes / 60), 99), minutes % 60)
    if now ~= goal then goal = now; send(now) end
end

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
guide(false)                                    -- the receiver is no more
keep_quiet(false)
