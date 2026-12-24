#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The rest of the car, as far as the buttons under the screen need it.

These are stand-ins. We have the firmware of the radio, not that of the climate
unit or of the units behind the ESC and stop-start buttons. What the radio is
told and what it asks has the layout that its own software uses, see
docs/front-panel.md; what the climate unit makes of a press is our choice, kept
simple.

rh850.py owns a Car, tells it what is pressed and carries its messages.
"""

# Controls of the front panel, enum control in machine/vp4r_panel.c
(START, VOLUME, POWER, MUTE, ESC_OFF, STOP_START_OFF, SCREEN_OFF, TUNE, ENTER,
 DRIVER_WARMER, DRIVER_COOLER, FAN, FAN_OFF, AUTO, PASSENGER_WARMER,
 PASSENGER_COOLER, AC, RECIRCULATION, FRONT_DEFROST, REAR_DEFROST) = range(20)
# and its lamps, enum lamp
(LAMP_ESC_OFF, LAMP_STOP_START_OFF, LAMP_AUTO, LAMP_AC, LAMP_RECIRCULATION,
 LAMP_FRONT_DEFROST, LAMP_REAR_DEFROST) = range(7)

# Temperatures are in the unit of the radio's message: half degrees Celsius
# above 8. The Climate page shows 16 as 16.0 and 40 as 28.0, less as LO, more as
# HI (seen with 15 and 41)
LOW, HIGH = 15, 41
# Where the air goes, in the numbers of the same message
FACE, FACE_AND_FEET, FEET, FRONT_GLASS, FEET_AND_GLASS = 1, 2, 3, 4, 5
FAN_MAX = 7
INFO_SIZE = 36
REPEAT_FIRST, REPEAT = 0.6, 0.25        # seconds, of a temperature button held

# The radio's requests (message 0x42 of vs_can: feature, value). The value is
# the wanted state, 0 or 1, or for up and down 1 pressed and 2 released, which
# has a number of its own
AIRFLOW = {1: FEET_AND_GLASS, 2: FACE, 3: FACE_AND_FEET, 4: FEET}
SYNC, POWER_RQ, AUTO_RQ, AC_RQ, RECIRCULATION_RQ = 5, 6, 7, 8, 9
FRONT_RQ, REAR_RQ, FAN_SET = 0x0A, 0x0B, 0x10
FAN_UP, FAN_UP_END, FAN_DOWN, FAN_DOWN_END = 0x11, 0x12, 0x13, 0x14
DRIVER_SET, PASSENGER_SET, MAX_AC = 0x18, 0x20, 0x77
WARMER = {0x19: ("driver", 1), 0x1B: ("driver", -1),
          0x21: ("passenger", 1), 0x23: ("passenger", -1)}
WARMER_END = {0x1A, 0x1C, 0x22, 0x24}

TEMPERATURE_BUTTONS = {
    DRIVER_WARMER: ("driver", 1), DRIVER_COOLER: ("driver", -1),
    PASSENGER_WARMER: ("passenger", 1), PASSENGER_COOLER: ("passenger", -1),
}


class Climate:
    """A climate unit with two zones."""
    STATE = ("on", "auto", "ac", "max_ac", "recirculation", "sync",
             "front_defrost", "rear_defrost", "fan", "airflow", "driver",
             "passenger")

    def __init__(self):
        self.on = True
        self.auto = self.max_ac = self.recirculation = False
        self.front_defrost = self.rear_defrost = self.sync = False
        self.ac = True
        self.fan = 2
        self.airflow = FACE
        self.driver = self.passenger = 28       # 22.0 degrees
        self.repeating = None                   # (zone, step), a button is held
        self.repeat_at = 0

    def info(self):
        """What the radio shows: message 0x41 to vs_can, exactly 36 bytes. A
        longer one overwrites the stack of its handler. Bytes that are not set
        here are of the rear zone, or only logged by the radio."""
        info = bytearray(INFO_SIZE)
        info[3], info[5] = self.driver, self.passenger
        info[7], info[8], info[9] = self.recirculation, self.ac, self.auto
        info[10] = self.fan
        info[11] = FRONT_GLASS if self.front_defrost else self.airflow
        info[12], info[13] = self.rear_defrost, self.sync
        info[32] = self.max_ac
        info[35] = self.on
        return bytes(info)

    def set_temperature(self, zone, value):
        setattr(self, zone, min(max(value, LOW), HIGH))
        if zone == "driver" and self.sync:
            self.passenger = self.driver
        elif zone == "passenger":
            self.sync = False
        self.max_ac = False

    def set_fan(self, speed):
        self.on = True
        self.auto = False
        self.fan = min(max(speed, 1), FAN_MAX)

    def set_auto(self, auto):
        self.auto = auto
        if auto:
            self.on = self.ac = True
            self.front_defrost = self.max_ac = False

    def set_ac(self, ac):
        self.ac = ac
        if ac:
            self.on = True
        else:
            self.max_ac = False

    def set_front_defrost(self, defrost):
        self.front_defrost = defrost
        if defrost:
            self.on = self.ac = True
            self.auto = self.max_ac = self.recirculation = False

    def set_max_ac(self, max_ac):
        self.max_ac = max_ac
        if max_ac:
            self.on = self.ac = self.recirculation = True
            self.auto = self.front_defrost = False

    def set_airflow(self, airflow):
        self.on = True
        self.auto = self.front_defrost = self.max_ac = False
        self.airflow = airflow

    def start_repeat(self, zone, step, now):
        self.set_temperature(zone, getattr(self, zone) + step)
        self.repeating = (zone, step)
        self.repeat_at = now + REPEAT_FIRST

    def press(self, control, now):
        """A button of the panel; True if this unit has it."""
        if control in TEMPERATURE_BUTTONS:
            self.start_repeat(*TEMPERATURE_BUTTONS[control], now)
        elif control == FAN_OFF:
            self.on = not self.on
        elif control == AUTO:
            self.set_auto(not self.auto)
        elif control == AC:
            self.set_ac(not self.ac)
        elif control == RECIRCULATION:
            self.recirculation = not self.recirculation
        elif control == FRONT_DEFROST:
            self.set_front_defrost(not self.front_defrost)
        elif control == REAR_DEFROST:
            self.rear_defrost = not self.rear_defrost
        else:
            return False
        return True

    def turn_fan(self, steps):
        self.set_fan((self.fan if self.on else 0) + steps)

    def request(self, feature, value, now):
        """The radio's Climate page; True if the feature is known."""
        if feature in AIRFLOW:
            self.set_airflow(AIRFLOW[feature])
        elif feature == SYNC:
            self.sync = value == 1
            if self.sync:
                self.passenger = self.driver
        elif feature == POWER_RQ:
            self.on = value == 1
        elif feature == AUTO_RQ:
            self.set_auto(value == 1)
        elif feature == AC_RQ:
            self.set_ac(value == 1)
        elif feature == RECIRCULATION_RQ:
            self.recirculation = value == 1
        elif feature == FRONT_RQ:
            self.set_front_defrost(value == 1)
        elif feature == REAR_RQ:
            self.rear_defrost = value == 1
        elif feature == MAX_AC:
            self.set_max_ac(value == 1)
        elif feature == FAN_SET:
            self.set_fan(value)
        elif feature in (FAN_UP, FAN_DOWN):
            self.turn_fan(1 if feature == FAN_UP else -1)
        elif feature == DRIVER_SET:
            self.set_temperature("driver", value)
        elif feature == PASSENGER_SET:
            self.set_temperature("passenger", value)
        elif feature in WARMER:
            self.start_repeat(*WARMER[feature], now)
        elif feature in WARMER_END:
            self.repeating = None
        elif feature not in (FAN_UP_END, FAN_DOWN_END):
            return False
        return True

    def periodic(self, now):
        """True if something has changed."""
        if not self.repeating or now < self.repeat_at:
            return False
        zone, step = self.repeating
        self.repeat_at = now + REPEAT
        old = getattr(self, zone)
        self.set_temperature(zone, old + step)
        return getattr(self, zone) != old


class Car:
    """The units that take the panel's presses besides the radio."""

    def __init__(self):
        self.climate = Climate()
        # The buttons switch these off and light their lamps. The radio is not
        # told: nothing in its software shows them (docs/front-panel.md)
        self.esc_off = self.stop_start_off = False

    def lamps(self):
        climate = self.climate
        lit = {LAMP_ESC_OFF: self.esc_off,
               LAMP_STOP_START_OFF: self.stop_start_off,
               LAMP_REAR_DEFROST: climate.rear_defrost}
        if climate.on:
            lit.update({LAMP_AUTO: climate.auto, LAMP_AC: climate.ac,
                        LAMP_RECIRCULATION: climate.recirculation,
                        LAMP_FRONT_DEFROST: climate.front_defrost})
        return sum(1 << lamp for lamp, on in lit.items() if on)

    def press(self, control, now):
        """True if the climate unit has something new for the radio"""
        if control == ESC_OFF:
            self.esc_off = not self.esc_off
        elif control == STOP_START_OFF:
            self.stop_start_off = not self.stop_start_off
        else:
            return self.climate.press(control, now)
        return False

    def release(self):
        self.climate.repeating = None

    def save(self):
        """For a VM snapshot, as JSON has it"""
        return {"esc_off": self.esc_off, "stop_start_off": self.stop_start_off,
                "climate": {name: getattr(self.climate, name)
                            for name in Climate.STATE}}

    def load(self, state):
        self.esc_off = state["esc_off"]
        self.stop_start_off = state["stop_start_off"]
        for name in Climate.STATE:
            setattr(self.climate, name, state["climate"][name])
