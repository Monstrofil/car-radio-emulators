-- What the radio's own services have to know: aa-receiver --hook runs "lua radio.lua WHAT on|off".
-- SPDX-License-Identifier: GPL-2.0-or-later
-- "sound on": the mixer plays the media player's input, "sound off": what was played before.
package.path = package.path .. ";/usr/bin/?.lua"
local service = require "service"
local MIXER, OURS, BEFORE = "com.harman.service.AudioMixerManager", "audioApp", "/tmp/aa-source"

local function source()
    local r = service.invoke(MIXER, "getProperties", {props = {"entertainmentSrc"}}, 3000)
    return r and r.entertainmentSrc and r.entertainmentSrc.source
end

local what, on = arg[1], arg[2] == "on"
if what == "sound" then
    local now = source()
    if on and now ~= OURS then
        local f = io.open(BEFORE, "w")
        if f then f:write(now or "fm"); f:close() end
        service.invoke(MIXER, "setEntertainmentSrc", {source = OURS}, 3000)
    elseif not on and now == OURS then
        local f = io.open(BEFORE)
        service.invoke(MIXER, "setEntertainmentSrc", {source = f and f:read("*l") or "fm"}, 3000)
        if f then f:close() end
    end
end
