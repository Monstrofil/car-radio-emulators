-- Between aa-receiver and the radio's own services: see control.c.
-- SPDX-License-Identifier: GPL-2.0-or-later
-- "sound on": the mixer plays the media player's input, "sound off": what was played before.
-- "listen": writes what the radio has to say. Needs "lua -s", which waits for signals after the script.
local service = require "service"
local MIXER, MANAGER, LAYERS = "com.harman.service.AudioMixerManager", "com.harman.service.AudioManager",
                               "com.harman.service.LayerManager"
local WHEEL, OURS, BEFORE = "com.harman.service.SWC", "audioApp", "/tmp/aa-source"

local function get(name, property)
    local r = service.invoke(name, "getProperties", {props = {property}}, 3000)
    return type(r) == "table" and r[property] or nil
end

local function sound(on)
    local now = (get(MIXER, "entertainmentSrc") or {}).source
    if on and now ~= OURS then
        local f = io.open(BEFORE, "w")
        if f then f:write(now or "fm"); f:close() end
        service.invoke(MIXER, "setEntertainmentSrc", {source = OURS}, 3000)
    elseif not on and now == OURS then          -- otherwise the user chose another source
        local f = io.open(BEFORE)
        service.invoke(MIXER, "setEntertainmentSrc", {source = f and f:read("*l") or "fm"}, 3000)
        if f then f:close() end
    end
end

local function write(line)
    io.stdout:write(line, "\n")
    io.stdout:flush()
end

local function listen()
    local layers = {}                           -- of the reversing camera and other video of the car
    local function screen() write(next(layers) and "screen taken" or "screen free") end

    service.subscribe(LAYERS, "activatedLayer", function(_, d) layers[d.activatedLayer] = true; screen() end)
    service.subscribe(LAYERS, "deactivatedLayer", function(_, d) layers[d.deactivatedLayer] = nil; screen() end)
    service.subscribe(MANAGER, "audioSource", function() write("source") end)
    -- Long presses, where the radio has a use of its own for a short one
    service.subscribe(WHEEL, "seekPlus", function(_, d) if d.press == "short" then write("key 87") end end)
    service.subscribe(WHEEL, "seekMinus", function(_, d) if d.press == "short" then write("key 88") end end)
    service.subscribe(WHEEL, "PTT_Press", function(_, d) if d.press == "long" then write("key 84") end end)
    service.subscribe(WHEEL, "Phone_Press", function(_, d) if d.press == "long" then write("leave") end end)

    local now = get(LAYERS, "activeVideoLayers")
    if not now then error("no answer from " .. LAYERS) end      -- aa-receiver tries again
    for _, layer in pairs(now) do layers[layer] = true end
    screen()
end

if arg[1] == "sound" then sound(arg[2] == "on") elseif arg[1] == "listen" then listen() end
