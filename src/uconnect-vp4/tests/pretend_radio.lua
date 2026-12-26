-- A radio of a few lines around ../platform/radio.lua, for test_radio.py: its services for sources, power and the interface, and its clock.
-- SPDX-License-Identifier: GPL-2.0-or-later
-- pretend_radio.lua RADIO.LUA < STEPS: the steps are Lua too, with the functions and tables below. An error or a failed assert ends it.
local script = arg[1]
local MANAGER, MIXER, POWER = "com.harman.service.AudioManager", "com.harman.service.AudioMixerManager", "com.harman.service.onOff"
HMI, WHEEL = "com.harman.service.HMIGateWay", "com.harman.service.SWC"
STATE, KEPT, BEFORE = "/tmp/phone-state-android", "/fs/etfs/usr/var/phone-source", "/tmp/phone-source"

files = {}                                      -- all that radio.lua reads and writes: name to text
heard = {}                                      -- what the receiver was told, since it was last emptied
told = {}                                       -- what the interface was told
radio = {source = "fm", tuner = "fm", power = "full_operation", mute = false, closed = 0, app = nil,
         there = {am = true, fm = true, sat = true, usb1 = false, aux = false, btsa = false}}
now = 0

local handlers, timers, answers, inside = {}, {}, {}, false
local function deliver(f, ...)                  -- as the radio does it: one after the other, and nothing else comes meanwhile
    inside = true
    f(...)
    inside = false
end

function signal(who, what, data)
    for _, f in ipairs(handlers[who .. what] or {}) do
        if inside then answers[#answers + 1] = function() f(nil, data) end else deliver(f, nil, data) end
    end
end

local function sources()
    local all = {audioApp1 = radio.app and {available = true, appId = radio.app, name = radio.app} or {available = false}}
    for name, there in pairs(radio.there) do all[name] = {available = there} end
    return all
end

function change(to, service)                    -- service "hmi": by the radio's screen
    radio.source = to
    if service then radio.last = to end
    if to == "fm" or to == "am" or to == "sat" then radio.tuner = to end
    signal(MANAGER, "audioSource", {source = to, service = service, [to] = sources()[to]})
end

function app(name, state)                       -- as the radio's program for apps says it
    if state == "running" then
        radio.app = name
        if not radio.shy then change("audioApp1") end
        radio.shy = false
    elseif radio.app == name then
        radio.app = nil
        radio.shy = radio.mute
        if radio.source == "audioApp1" then change(radio.tuner, radio.last == radio.tuner and "hmi" or nil) end
    end
end

function power(state)
    radio.power = state
    signal(POWER, "powerModeState", {value = state})
end

function mute(is)                               -- the media player closes the input with it, and leaves it to its own music to open it
    radio.mute = is
    if is then radio.closed = 8 end
    signal(MANAGER, "userMuteState", {source = radio.source, state = is})
end

local calls = {
    getAudioSource = function() return {source = radio.source} end,
    getAvailableAudioSources = sources,
    getUserMuteStatus = function() return {state = radio.mute} end,
    setAudioSource = function(what)
        if what.source == "audioApp1" and not radio.app then return {} end
        radio.mute = false                      -- a source that is chosen is meant to be heard
        change(what.source)
        return {}
    end,
    getProperties = function(what)
        local name = what.props[1]
        if name == "lastTunerMode" then return {[name] = {sourceType = radio.tuner}} end
        if name == "activeVideoLayers" then return radio.layers == false and {} or {[name] = {}} end
        return {[name] = name == "powerModeState" and radio.power or nil}
    end,
    getDebugInfo = function() return {muteClientTable = {["16"] = {id = 16, muxMuteMask = radio.closed, serviceName = "MediaService"}}} end,
    setEntertainmentSrcMute = function(what)
        if what.id == 16 and what.input == "MME" and not what.mute then radio.closed = 0 end
    end,
    requestInformationSource = function() return {} end,
    releaseInformationSource = function() return {} end,
    smartphone = function(what) told[#told + 1] = what end
}

package.preload.service = function()
    return {
        invoke = function(_, name, what)
            assert(not inside, name .. ": nobody hears what the radio needs while this waits")
            return calls[name](what)
        end,
        asyncInvoke = function(_, name, what, answer)
            assert(type(answer) == "function", name .. ": not a function for the answer")
            answers[#answers + 1] = function() answer(calls[name](what)) end
        end,
        subscribe = function(who, what, f)
            handlers[who .. what] = handlers[who .. what] or {}
            table.insert(handlers[who .. what], f)
        end,
        subscribeOwnerChanged = function() end,
        nameHasOwner = function() return false end
    }
end

package.preload.timer = function()              -- Lua collects a timer that nobody holds, as that of the radio
    return {new = function(f)
        local t, held = {}, newproxy(true)
        local meta = getmetatable(held)
        meta.__gc = function() timers[t] = nil end
        meta.__index = {
            start = function(_, ms, times) t.f, t.every, t.times, t.at = f, ms / 1000, times, now + ms / 1000; timers[t] = true end,
            stop = function() timers[t] = nil end
        }
        return held
    end}
end

function pass(seconds)
    local to = now + seconds
    while true do
        collectgarbage()
        while answers[1] do deliver(table.remove(answers, 1)) end
        local next
        for t in pairs(timers) do
            if t.at <= to and (not next or t.at < next.at) then next = t end
        end
        if not next then break end
        now = next.at
        next.at = now + next.every
        if next.times then
            next.times = next.times - 1
            if next.times == 0 then timers[next] = nil end
        end
        deliver(next.f)
    end
    now = to
end

io.open = function(name, how)
    if how == "w" then
        local text = ""
        return {write = function(_, ...) text = text .. table.concat {...} end, close = function() files[name] = text end}
    end
    return files[name] and {read = function() return files[name]:match("[^\n]*") end, close = function() end}
end
io.stdout = {write = function(_, line) heard[#heard + 1] = line; heard[line] = now; return true end, flush = function() return true end}
os.remove = function(name) files[name] = nil end
os.execute = function(command)
    local name, state = command:match('"appId":"([^"]*)".*"state":"([^"]*)"')
    if name then app(name, state) end
end
os.exit = function(status) error("exit " .. status) end
os.getenv = function() return "android" end

function run(...)                               -- radio.lua with these arguments
    _G.arg = {[0] = script, ...}                -- plain "arg" is this function's own
    dofile(script)
end
function die() handlers, timers, answers = {}, {}, {}; inside = false end       -- the listener's end
function forget() for k in pairs(heard) do heard[k] = nil end end
function number(line)
    local n = 0
    for _, l in ipairs(heard) do if l == line then n = n + 1 end end
    return n
end

local steps = assert(loadstring(io.read("*a"), "=steps"))
steps()
