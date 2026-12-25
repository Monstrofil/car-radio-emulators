-- Only for tests, "journey.py --overlay" puts it into an image: asks for the reversing camera while the car is in R.
-- SPDX-License-Identifier: GPL-2.0-or-later
-- In a car the camera has a trigger of its own, which the emulator lacks. There is no camera either: its picture is black.
-- Needs "lua -s", which waits for signals after the script.
local service = require "service"
local CAR, LAYERS = "com.harman.service.VehicleStatus", "com.harman.service.LayerManager"
local on = false

local function gear(name)
    local now = tostring(name):upper():sub(1, 1) == "R"
    print("test camera: gear " .. tostring(name))
    if now ~= on then
        on = now
        service.asyncInvoke(LAYERS, "requestDisplay", {requester = "camera", value = tostring(on)}, function() end)
    end
end

service.subscribe(CAR, "currentGear", function(_, d) gear(d.currentGear) end)
print("test camera: waits for R")
service.asyncInvoke(CAR, "getProperties", {props = {"currentGear"}}, function(r)        -- it may be there already
    if type(r) == "table" and r.currentGear then gear(r.currentGear) end
end)
