-- Between a receiver for phones and the radio's own services: see control.c.
-- SPDX-License-Identifier: GPL-2.0-or-later
-- "state STATE", "leave": to the radio's interface, see show.c and flash/smartphone.py.
-- "sound on": the radio's source is ours, "sound off": what it was before. "sound beside|alone": ours for a short while.
-- "listen": writes what the radio has to say. Needs "lua -s", which waits for signals after the script.
local service = require "service"
local timer = require "timer"
local MANAGER, LAYERS = "com.harman.service.AudioManager", "com.harman.service.LayerManager"
local MIXER = "com.harman.service.AudioMixerManager"
local BLUETOOTH = "com.harman.service.BluetoothService"
-- The radio's interface passes any call on to its Flash part, as changed by flash/build.py, and nobody answers it
local HMI, POWER, STATE = "com.harman.service.HMIGateWay", "com.harman.service.onOff", "/tmp/phone-state-"
local WHEEL, CAR, BEFORE = "com.harman.service.SWC", "com.harman.service.VehicleStatus", "/tmp/phone-source"
-- The radio's own source for the sound of a phone's apps: the input of the media player, where the receiver plays
local OURS = "audioApp1"
-- Android phones and iPhones have a receiver each, and both use this script. The interface shows one phone at a time
local PHONE = os.getenv("PHONE") or "android"
local OTHER = STATE .. (PHONE == "apple" and "android" or "apple")
STATE = STATE .. PHONE
-- As what the radio's list of its sources knows it. The same for both kinds: it has room for one
local APP = "smartphone"
-- Off is what the radio's own screen and sound go by, not the ignition: it may play on for a while without that
local OFF = {standby = true, idle = true, partial_mode = true}
-- Whose sound it was when the radio was switched off, and the radio's last station: "android fm"; stays over a complete stop
local KEPT = "/fs/etfs/usr/var/phone-source"
local STATIONS = {fm = true, am = true, sat = true, dab = true, mw = true, lw = true}

local function get(name, property)
    local r = service.invoke(name, "getProperties", {props = {property}}, 3000)
    if type(r) == "table" then return r[property] end               -- may be false
end

local function source() return (service.invoke(MANAGER, "getAudioSource", {}, 3000) or {}).source end

local function line(name)
    local f = io.open(name)
    local l = f and f:read("*l")
    if f then f:close() end
    return l
end

-- An app with sound "runs": with that the radio has our source among its own, also for the button "mode" at the wheel, and comes
-- back to it. Its list goes by this signal of the program for apps, whoever sends it. The radio changes to the source at once.
-- "stopped" takes it away; while it plays that would be a change to the radio
local function app(is)
    os.execute("/fs/mmc0/app/bin/dbus-send --session --type=signal /com/harman/service/AppManager com.harman.ServiceIpc.Emit " ..
               "string:operStatus 'string:" .. '{"appId":"' .. APP .. '","name":"' .. (PHONE == "apple" and "CarPlay" or "Android Auto") ..
               '","state":"' .. is .. '","type":"audio","daemon":true,"hasGUI":false}' .. "'")
end

-- Whose app is behind our source, by the radio's list of all sources or its news of the present one; nil: none. The radio's own apps
-- with sound have the same source, and that is not ours then
local function whose(all) return type(all) == "table" and type(all[OURS]) == "table" and all[OURS].appId or nil end
local ANOTHER = "another app"
local function named(name, all) return name == OURS and (whose(all) or APP) ~= APP and ANOTHER or name end

local function sources() return service.invoke(MANAGER, "getAvailableAudioSources", {}, 3000) end

-- The radio changes its source step by step. A call to its mixer meanwhile, and it stays in the middle for good
local function changed(so, times)
    for _ = 1, times or 20 do
        if so() then return true end
        os.execute("sleep 0.2")
    end
    if not times then io.stderr:write("the radio does not change its source\n") end
end

-- Our source shares its input of the mixer with the media player, which mutes it when it stops, and only opens it when it plays
-- again itself. After USB as the source, or the radio's mute, we would be silent for good. So open it in the player's name
local function open_input(all, call)
    for _, who in pairs(type(all) == "table" and all.muteClientTable or {}) do
        if who.serviceName == "MediaService" and who.muxMuteMask ~= 0 then
            call(MIXER, "setEntertainmentSrcMute", {id = who.id, input = "MME", mute = false}, 3000)
        end
    end
end

-- Other sounds than the radio's source are on a stack of its mixer, the most urgent one is heard. Seen with FM:
--   nav            ours comes from the left side only, FM goes on at the right. So the radio's own navigation speaks
--   app_high_tts   ours comes from all sides at the volume of the radio's own voice, FM is silent
-- To take away what is not there does no harm
local SHORT = {beside = "nav", alone = "app_high_tts"}

local function remember(what)
    if what == "poweroff" or what == ANOTHER then return end    -- the first is the radio's word while it is off. Nobody can go back to them
    local f = io.open(BEFORE, "w")
    if f then f:write(what or "fm"); f:close() end
end

-- Away from our source, to what the radio played before, if that is still there. Otherwise our app stops, and the radio goes to its last
-- station by itself, as after a stick. So too if the user has muted it: a source that we choose would end that.
-- @ask is service.invoke or asyncInvoke, with the function for the answer
local function back(ask)
    ask(MANAGER, "getAvailableAudioSources", {}, function(all)
        ask(MANAGER, "getUserMuteStatus", {}, function(mute)
            local before = line(BEFORE)
            local there = before and type(all) == "table" and type(all[before]) == "table" and all[before].available
            if there and not (type(mute) == "table" and mute.state == true) then
                ask(MANAGER, "setAudioSource", {source = before}, function() end)
            else
                app("stopped")
            end
        end)
    end)
end

local function sound(how)
    local all = sources()
    local now, done = named(source(), all), true
    -- A radio that is busy may not answer in time; what it answers may be a no
    if SHORT[how] then done = service.invoke(MIXER, "requestInformationSource", {source = SHORT[how]}, 3000) end
    for name, input in pairs(SHORT) do
        if name ~= how then done = service.invoke(MIXER, "releaseInformationSource", {source = input}, 3000) and done end
    end
    if how == "on" then
        if now ~= OURS then
            remember(now)
            local function is() return source() == OURS and whose(sources()) == APP end
            local function choose() service.invoke(MANAGER, "setAudioSource", {source = OURS}, 3000) end
            if whose(all) == APP then
                choose()
                done = changed(is)
            else
                app("running")                  -- the radio chooses a new app by itself, but not after one has stopped under mute
                done = changed(is, 10)
                if not done then choose(); done = changed(is) end
            end
        end
        if done then open_input(service.invoke(MIXER, "getDebugInfo", {}, 3000), service.invoke) end
    -- Otherwise the user chose another source. When the radio is switched off it is ours that comes back, as with a stick; and a
    -- change now could end in a radio that plays without ignition
    elseif how == "off" and now == OURS and not OFF[get(POWER, "powerModeState")] then
        local function other() return named(source(), sources()) ~= OURS end
        back(function(whom, what, how, answer) answer(service.invoke(whom, what, how, 3000)) end)
        done = changed(other)
        if not done then                        -- silent for good otherwise
            service.invoke(MANAGER, "setAudioSource", {source = "fm"}, 3000)
            done = changed(other)
        end
    end
    if not done then os.exit(1) end             -- the receiver tries again, or tells the phone
end

local function tell(what)
    what.phone = what.phone or PHONE
    service.asyncInvoke(HMI, "smartphone", what, function() end)
end

local function state(now)
    local f = io.open(STATE, "w")               -- for an interface that starts later
    if f then f:write(now); f:close() end
    tell {state = now}
end

local function write(line)
    if not (io.stdout:write(line, "\n") and io.stdout:flush()) then os.exit(1) end     -- the receiver is no more
end

local function listen()
    -- A call from in here may not wait for its answer: meanwhile nobody hears what the radio needs
    local function later(whom, what, how, answer) service.asyncInvoke(whom, what, how, answer or function() end) end
    local on                                    -- the radio; nil: not known yet
    local layers = {}                           -- of the reversing camera and other video of the car
    local shown = {}                            -- what the interface says: page, free, bar
    local function screen() write(shown.free and not next(layers) and "screen free" or "screen taken") end

    local seen                                  -- told of the camera
    local function camera()
        local on = next(layers) and "camera yes" or "camera no"
        if on ~= seen then seen = on; write(on) end
    end

    -- After a complete stop the radio begins with its last source, if that is there: a stick is, but a phone comes later. So choose
    -- it when it has come, unless the user was faster. Not if he had stopped its music: then the radio's station is what he wants to hear
    local plays, last                           -- the source, and what it was before the radio went off
    local function written() return (line(KEPT) or ""):match("^(%S*) ?(%S*)") end
    local whom, station = written()
    local wanted, kept = true, whom == PHONE and 90 or 0
    local function keep(yes)
        if yes == (written() == PHONE) then return end
        local f = yes and io.open(KEPT, "w")
        if f then f:write(PHONE, " ", station); f:close() elseif not yes then os.remove(KEPT) end
    end
    local function chosen()
        if kept > 0 then kept = 0; keep(false) end
    end

    service.subscribe(HMI, "smartphone", function(_, d)
        local ours = d.phone == PHONE
        if d.page ~= nil then
            shown = ours and d or {}
            screen()                            -- first: nothing else is urgent
            write(shown.page and "page yes" or "page no")
            write(shown.bar and "bar yes" or "bar no")
        end
        if d.hello then                         -- it has started
            local now = line(STATE)
            if now then tell {state = now} end
            -- Without the chip its receiver has ended, and cannot answer
            if line(OTHER) == "nochip" then tell {phone = "apple", state = "nochip"} end
            write("again")
        end
        if not ours then return end
        if d.wanted ~= nil then
            wanted = d.wanted
            if on == false and not wanted then keep(false) end      -- stopped just before the radio went off
        end
        if d.key then write("key " .. d.key) end
        if d.stop then write("end") end         -- the user wants so
        if d.start then write("start") end
    end)

    service.subscribe(LAYERS, "activatedLayer", function(_, d) layers[d.activatedLayer] = true; screen(); camera() end)
    service.subscribe(LAYERS, "deactivatedLayer", function(_, d) layers[d.deactivatedLayer] = nil; screen(); camera() end)
    local function opened()
        if plays ~= OURS then return end
        later(MIXER, "getDebugInfo", {}, function(all)
            open_input(all, function(whom, what, how) later(whom, what, how) end)       -- not with invoke's time
        end)
    end
    -- The radio writes to the cluster when its source changes, and after a pause; a second later it is done
    local again = timer.new(function() write("again"); opened() end)
    local function soon() again:stop(); again:start(1000, 1) end
    local function now(name)
        plays = name
        if name ~= "poweroff" then last = name end
        if STATIONS[name] then station = name end
        if name == OURS then write("ours") else remember(name); write("source") end
    end
    service.subscribe(MANAGER, "audioSource", function(_, d)
        if d.service == "hmi" then
            chosen()
            -- Or our app has stopped, and that is the station that the user had chosen last. The interface takes no notice of news with its
            -- own name, and would go on with the phone
            if plays == OURS then
                later(MANAGER, "getAvailableAudioSources", {}, function(all)
                    if whose(all) ~= APP then tell {source = true} end
                end)
            end
        end
        now(named(d.source, d))
        if plays == OURS then soon() end
    end)
    service.subscribe(WHEEL, "modeAdvance", chosen)     -- also a choice, but the news of the source does not say so
    -- We begin some seconds later than the radio does, and it may have begun to play another source by its user's choice
    local first = source()
    if first and first ~= OURS and first ~= "poweroff" and station ~= "" and first ~= station then chosen() end
    if station == "" then station = (get(MANAGER, "lastTunerMode") or {}).sourceType or "" end
    if first then now(named(first, sources())) end      -- a change that nobody has heard would be lost for good
    -- What the radio itself puts before all other sound. In a call without hands-free car.lua asks for "phone", see there
    local urgent, sounds = {phone = true, ecall = true, speech = true, phone_vr = true, emergency_tts = true, traffic = true, tbm_mute = true}, {}
    service.subscribe(MIXER, "interruptSrc", function(_, d)
        if urgent[d.source] then
            sounds[d.source] = d.action == "added" or nil
            tell {busy = next(sounds) ~= nil}   -- first: a pause of the phone is not the user's then
            write(next(sounds) and "busy yes" or "busy no")
            if not next(sounds) then opened() end
        end
    end)
    service.subscribe(MANAGER, "userMuteState", function(_, d)
        if d.state == false then opened() end
        soon()
    end)
    service.subscribe(HMI, "routeGuidanceStatus", function(_, d) if d.status == "active" then write("guidance") end end)
    -- Long presses, where the radio has a use of its own for a short one
    service.subscribe(WHEEL, "seekPlus", function(_, d) if d.press == "short" then write("key 87") end end)
    service.subscribe(WHEEL, "seekMinus", function(_, d) if d.press == "short" then write("key 88") end end)
    service.subscribe(WHEEL, "PTT_Press", function(_, d) if d.press == "long" then write("key 84") end end)
    service.subscribe(WHEEL, "Phone_Press", function(_, d) if d.press == "long" then tell {turn = true} else write("phone") end end)
    service.subscribe(WHEEL, "phonePickUp", function() write("phone accept") end)
    service.subscribe(WHEEL, "phoneHangUp", function() write("phone end") end)

    -- The radio's own hands-free. Written from what its interface expects; in the emulator there is no Bluetooth, and this was never seen
    local function bluetooth(here) write(here and "handsfree here" or "handsfree none") end
    service.subscribeOwnerChanged(BLUETOOTH, function(_, _, new) bluetooth(new and new ~= "") end)
    service.subscribe(BLUETOOTH, "serviceConnected", function(_, d) if d.service == "HFPGW" then write("handsfree linked") end end)
    service.subscribe(BLUETOOTH, "serviceDisconnected", function(_, d) if d.service == "HFPGW" then bluetooth(true) end end)
    bluetooth(service.nameHasOwner(BLUETOOTH))

    local alone, known, runs = 0, true, false
    local function power(state)
        local was = on
        on = not OFF[state]; alone = 0
        -- The first look is no change: whoever listened before has seen that
        if was and not on then keep(kept > 0 or last == OURS and runs and wanted)
        elseif was == false and on and kept == 0 then keep(false) end
        write(on and "power yes" or "power no")
    end
    service.subscribe(POWER, "powerModeState", function(_, d) power(d.value) end)
    power(get(POWER, "powerModeState"))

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
    local KNOWN = {"vehicleInMotion", "vehicleInPark", "headlightsOn"}
    for _, name in ipairs(KNOWN) do
        service.subscribe(CAR, name, function(_, d) heard(name, d[name]) end)
        heard(name, get(CAR, name))
    end

    local now = get(LAYERS, "activeVideoLayers")
    if not now then error("no answer from " .. LAYERS) end      -- the receiver tries again
    for _, layer in pairs(now) do layers[layer] = true end
    screen()
    camera()
    tell {ask = true, busy = false}             -- the interface says again what is shown
    -- The radio starts with its last source. If that was the phone and it does not come, somebody has to give the sound back; and
    -- without a phone the source does not stay in the radio's list. Both receivers may do this, the second time it changes nothing
    local COMES = {found = true, connecting = true, running = true}
    local function lonely()
        local mine, other = line(STATE), line(OTHER)
        runs = mine == "running"
        if kept > 0 and on then
            kept = kept - 1
            if runs and plays ~= OURS then app("running") end
            if runs or kept == 0 then chosen() end
        end
        if not on or COMES[mine] or COMES[other] then alone, known = 0, true; return end
        alone = alone + 1
        if plays ~= OURS then
            if known and alone > 4 then
                known = false
                later(MANAGER, "getAvailableAudioSources", {}, function(all)
                    if whose(all) == APP then app("stopped") end
                end)
            end
        elseif alone % 12 == (mine == "unplugged" and 3 or 0) then
            if alone < 13 then back(later) else later(MANAGER, "setAudioSource", {source = "fm"}) end
        end
    end
    -- After a cold start that service comes later than we do, and tells only changes: a car that stands would count as driving
    -- A global: nobody else holds this one, and Lua collects a timer that nobody holds. Then "alive" ends some time later
    seconds = timer.new(function()
        write("alive")
        lonely()
        for _, name in ipairs(KNOWN) do
            if car[name] == nil then
                later(CAR, "getProperties", {props = {name}}, function(r)
                    if type(r) == "table" and r[name] ~= nil and car[name] == nil then heard(name, r[name]) end
                end)
            end
        end
    end)
    seconds:start(1000)
end

if arg[1] == "sound" then sound(arg[2]) elseif arg[1] == "listen" then listen()
elseif arg[1] == "state" then state(arg[2]) elseif arg[1] == "leave" then tell {leave = true} end
