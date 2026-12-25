-- Between aa-receiver and the radio's own services: see control.c.
-- SPDX-License-Identifier: GPL-2.0-or-later
-- "state STATE", "leave": to the radio's interface, see show.c and flash/android_auto.py.
-- "sound on": the radio's source is ours, "sound off": what it was before.
-- "listen": writes what the radio has to say. Needs "lua -s", which waits for signals after the script.
local service = require "service"
local MANAGER, LAYERS = "com.harman.service.AudioManager", "com.harman.service.LayerManager"
local WHEEL, CAR, BEFORE = "com.harman.service.SWC", "com.harman.service.VehicleStatus", "/tmp/aa-source"
-- The radio's interface. It passes any call on to its Flash part, as changed by flash/build.py, and nobody answers it
local SHOW, STATE = "com.harman.service.HMIGateWay", "/tmp/aa-state"
-- The radio's own source for the sound of a phone's apps: the input of the media player, where aa-receiver plays
local OURS = "audioApp1"

local function get(name, property)
    local r = service.invoke(name, "getProperties", {props = {property}}, 3000)
    if type(r) == "table" then return r[property] end               -- may be false
end

local function source() return (service.invoke(MANAGER, "getAudioSource", {}, 3000) or {}).source end

-- The radio changes its source step by step. A call to its mixer meanwhile, and it stays in the middle for good
local function change(to)
    service.invoke(MANAGER, "setAudioSource", {source = to}, 3000)
    for _ = 1, 20 do
        if source() == to then return end
        os.execute("sleep 0.2")
    end
    io.stderr:write("the radio does not change its source to ", to, "\n")
end

local function sound(on)
    local now = source()
    if on and now ~= OURS then
        local f = io.open(BEFORE, "w")
        if f then f:write(now or "fm"); f:close() end
        change(OURS)
    elseif not on and now == OURS then          -- otherwise the user chose another source
        local f = io.open(BEFORE)
        change(f and f:read("*l") or "fm")
        if f then f:close() end
    end
end

local function tell(what) service.asyncInvoke(SHOW, "androidAuto", what, function() end) end

local function state(now)
    local f = io.open(STATE, "w")               -- for an interface that starts later
    if f then f:write(now); f:close() end
    tell {state = now}
end

local function write(line)
    if not (io.stdout:write(line, "\n") and io.stdout:flush()) then os.exit(1) end     -- aa-receiver is no more
end

local function listen()
    local layers = {}                           -- of the reversing camera and other video of the car
    local shown = {}                            -- what the interface says: page, free, bar
    local function screen() write(shown.free and not next(layers) and "screen free" or "screen taken") end

    service.subscribe(SHOW, "androidAuto", function(_, d)
        if d.hello then
            local f = io.open(STATE)
            if f then tell {state = f:read("*l")}; f:close() end
        end
        if d.key then write("key " .. d.key) end
        if d.page == nil then return end
        shown = d
        screen()                                -- first: nothing else is urgent
        write(d.page and "page yes" or "page no")
        write(d.bar and "bar yes" or "bar no")
    end)

    service.subscribe(LAYERS, "activatedLayer", function(_, d) layers[d.activatedLayer] = true; screen() end)
    service.subscribe(LAYERS, "deactivatedLayer", function(_, d) layers[d.deactivatedLayer] = nil; screen() end)
    service.subscribe(MANAGER, "audioSource", function(_, d) if d.source ~= OURS then write("source") end end)
    -- Long presses, where the radio has a use of its own for a short one
    service.subscribe(WHEEL, "seekPlus", function(_, d) if d.press == "short" then write("key 87") end end)
    service.subscribe(WHEEL, "seekMinus", function(_, d) if d.press == "short" then write("key 88") end end)
    service.subscribe(WHEEL, "PTT_Press", function(_, d) if d.press == "long" then write("key 84") end end)
    service.subscribe(WHEEL, "Phone_Press", function(_, d) if d.press == "long" then tell {turn = true} end end)

    -- What the radio itself goes by. In P and at rest, all else is driving, also what is not known
    local car = {}
    local function heard(name, value)
        car[name] = value
        if name == "headlightsOn" then
            write(value == true and "night yes" or "night no")
        else
            write(car.vehicleInPark == "true" and car.vehicleInMotion == false and "driving no" or "driving yes")
        end
    end
    for _, name in ipairs {"vehicleInMotion", "vehicleInPark", "headlightsOn"} do
        service.subscribe(CAR, name, function(_, d) heard(name, d[name]) end)
        heard(name, get(CAR, name))
    end

    local now = get(LAYERS, "activeVideoLayers")
    if not now then error("no answer from " .. LAYERS) end      -- aa-receiver tries again
    for _, layer in pairs(now) do layers[layer] = true end
    screen()
    tell {ask = true}                           -- the interface says again what is shown
end

if arg[1] == "sound" then sound(arg[2] == "on") elseif arg[1] == "listen" then listen()
elseif arg[1] == "state" then state(arg[2]) elseif arg[1] == "leave" then tell {leave = true} end
