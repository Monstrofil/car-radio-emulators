#!/usr/bin/env python3
"""../platform/radio.lua, between a receiver and the radio's services, against the pretend radio of pretend_radio.lua. Needs Lua 5.1 as "lua5.1" or
as CMC_LUA says.

SPDX-License-Identifier: GPL-2.0-or-later
"""
import os
import shutil
import subprocess
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
LUA = os.environ.get("CMC_LUA") or shutil.which("lua5.1")


@unittest.skipUnless(LUA, "Lua 5.1 is not installed")
class Radio(unittest.TestCase):
    def steps(self, steps):
        r = subprocess.run([LUA, os.path.join(HERE, "pretend_radio.lua"), os.path.join(HERE, "../platform/radio.lua")], input=steps,
                           capture_output=True, text=True, timeout=20)
        self.assertFalse(r.returncode or r.stderr, r.stderr)

    def test_alive(self):
        """The listener speaks once a second for as long as it runs"""
        self.steps("""
            run "listen"
            pass(600)
            assert(number "alive" == 600)""")

    def test_first_word(self):
        """A new listener says whose the source is: the change may have come while there was none"""
        self.steps("""
            run "listen"
            assert(number "source" == 1 and number "ours" == 0)
            die(); forget()
            app("smartphone", "running")
            run "listen"
            assert(number "ours" == 1 and number "source" == 0)""")

    def test_own_app(self):
        """The radio's own apps with sound have the same source as the phone. They play on, with and without a phone"""
        for state in "none", "unplugged", "ended", "running":
            with self.subTest(state):
                self.steps("""
                    files[STATE] = "%s"
                    run "listen"
                    pass(20); forget()
                    app("tunes", "running")
                    assert(number "source" == 1 and number "ours" == 0)
                    pass(60)
                    assert(radio.source == "audioApp1" and radio.app == "tunes")
                    assert(files[BEFORE] == "fm")
                    run("sound", "off")
                    assert(radio.source == "audioApp1")
                    die(); forget()
                    run "listen"                -- it plays already when this begins
                    pass(60)
                    assert(number "source" == 1 and number "ours" == 0 and radio.app == "tunes")
                    power "standby"
                    assert(not files[KEPT])""" % state)

    def test_phone_after_an_own_app(self):
        self.steps("""
            app("tunes", "running")
            run("sound", "on")
            assert(radio.source == "audioApp1" and radio.app == "smartphone")""")

    def test_back(self):
        """Away from our source: to the one before, if that is there. If not, or if the radio is muted, to the last station as after a stick"""
        for before, there, mute, after in (("usb1", True, "false", "usb1"), ("usb1", False, "false", "am"), ("aux", False, "false", "am"),
                                           ("btsa", False, "false", "am"), ("am", True, "true", "am"), ("usb1", True, "true", "am")):
            for gone in True, False:            # after a session, and after the ignition with no phone there
                with self.subTest(before=before, there=there, mute=mute, gone=gone):
                    self.steps("""
                        change "am"; change "%s"
                        files[STATE] = "running"
                        run("sound", "on")
                        radio.there.usb1, radio.mute = %s, %s
                        if %s then
                            files[STATE] = "unplugged"
                            run "listen"
                            pass(5)
                        else
                            run("sound", "off")
                        end
                        assert(radio.source == "%s" and radio.mute == %s, radio.source .. " " .. tostring(radio.mute))
                        """ % (before, str(there).lower(), mute, str(gone).lower(), after, mute))

    def test_receiver_killed(self):
        """hook.sh after: "sound off", though the state still says that there is a session. The phone comes again, or the other one"""
        for before, there, mute, after in (("usb1", "true", "false", "usb1"), ("usb1", "false", "false", "am"), ("usb1", "true", "true", "am")):
            for between in 3, 20:                   # seconds: with the longer one the app has left the radio's list
                with self.subTest(before=before, there=there, mute=mute, between=between):
                    self.steps("""
                        change("am", "hmi"); change "%s"
                        files[STATE] = "running"
                        run "listen"
                        run("sound", "on")
                        pass(5)
                        die()
                        radio.there.usb1, radio.mute = %s, %s
                        run("sound", "off")
                        assert(radio.source == "%s" and radio.mute == %s, radio.source)
                        files[STATE] = "none"
                        forget()
                        run "listen"
                        assert(number "source" == 1 and number "ours" == 0)
                        pass(%d)
                        assert(radio.source == "%s" and not files[KEPT])
                        files[STATE] = "running"
                        radio.mute = false
                        run("sound", "on")
                        assert(radio.source == "audioApp1" and radio.app == "smartphone")
                        pass(30)
                        assert(radio.source == "audioApp1" and radio.app == "smartphone")""" % (before, there, mute, after, mute, between, after))

    def test_leaves_the_list(self):
        """Without a phone it is no longer among the radio's sources"""
        self.steps("""
            files[STATE] = "running"
            run "listen"
            app("smartphone", "running"); change("fm", "hmi")
            pass(20)
            assert(radio.app == "smartphone")
            files[STATE] = "unplugged"
            pass(10)
            assert(not radio.app and radio.source == "fm")""")

    # A phone plays, and the ignition goes off
    OFF = """
        files[STATE] = "running"
        run "listen"
        run("sound", "on")
        pass(5)
        power "standby"
        files[STATE] = "ended"
        change "poweroff"
        pass(3)
    """
    # The radio has started from the beginning, with its last station, and a phone comes after a while
    COLD = """
        die(); forget()
        files[STATE], radio.app, radio.power = nil, nil, "full_operation"
        change "fm"
        run "listen"
        pass(20)
        %s
        files[STATE] = "running"
        pass(5)
        """

    def test_cold_start(self):
        """The phone is the source again after a complete stop, unless the user chooses something: at the screen, or with the wheel's button"""
        for choice, after in (("", "audioApp1"), ("change('sat', 'hmi')", "sat"), ("signal(WHEEL, 'modeAdvance', {number = 1}); change 'sat'", "sat"),
                              ("change 'sat'", "audioApp1")):
            with self.subTest(choice):
                self.steps(self.OFF + "assert(files[KEPT] == 'android fm')" + self.COLD % choice +
                           "assert(radio.source == '%s' and not files[KEPT], radio.source)" % after)

    def test_chosen_before_we_listen(self):
        """With the wheel's button, or at the screen, in the first half minute: the radio begins with its last station otherwise"""
        for last, now, after in ("fm", "am", "am"), ("am", "am", "audioApp1"), ("am", "usb1", "usb1"):
            with self.subTest(last=last, now=now):
                self.steps("change '%s'" % last + self.OFF + self.COLD.replace('change "fm"', "change '%s'" % now) % "" +
                           "assert(radio.source == '%s', radio.source)" % after)

    def test_new_listener(self):
        """What the radio's power was before nobody knows: the first look at it is no change"""
        again = "die(); run 'listen'; pass(5)"
        early = """
            die()                               -- the first one of a cold start ends, since a service is not there yet
            radio.layers, radio.power = false, "standby"
            assert(not pcall(run, "listen"))
            die()
            radio.layers = nil"""
        self.steps(self.OFF + again + self.COLD % "" + "assert(radio.source == 'audioApp1', radio.source)")
        self.steps(self.OFF + early + self.COLD % "" + "assert(radio.source == 'audioApp1', radio.source)")
        self.steps(self.OFF + again + """
            power "full_operation"
            change "audioApp1"
            files[STATE] = "running"
            pass(5)
            assert(not files[KEPT] and radio.source == "audioApp1")""")

    def test_short_drive(self):
        """Off again before the phone has come"""
        self.steps(self.OFF + self.COLD.replace("files[STATE] = \"running\"", "") % "power 'standby'; pass(3)" + self.COLD % "" +
                   "assert(radio.source == 'audioApp1', radio.source)")

    def test_other_source_at_the_end(self):
        self.steps(self.OFF.replace("pass(5)", "pass(5); change('fm', 'hmi')") + "assert(not files[KEPT])" + self.COLD % "" +
                   "assert(radio.source == 'fm')")

    def test_stopped_by_the_user(self):
        """A phone that was paused is not chosen after a complete stop. The interface says so, perhaps only when the radio is off already"""
        word = "signal(HMI, 'smartphone', {phone = 'android', wanted = false})"
        for steps in self.OFF.replace("pass(5)", "pass(5); " + word), self.OFF + word:
            self.steps(steps + "assert(not files[KEPT])" + self.COLD % "" + "assert(radio.source == 'fm')")

    def test_after_a_mute(self):
        """The radio lists an app that comes back, but does not choose it if the last one has stopped under mute"""
        self.steps("""
            run("sound", "on")
            mute(true); radio.there.fm = false
            run("sound", "off")
            assert(radio.source == "fm" and radio.mute)
            mute(false)
            run("sound", "on")
            assert(radio.source == "audioApp1")""")

    def test_news_without_notice(self):
        """Our app stops, and the radio names the interface as the one who wanted the station. Not after a touch of the user"""
        self.steps("""
            change("fm", "hmi")
            files[STATE] = "running"
            run "listen"
            app("smartphone", "running"); pass(2)
            told = {}
            change("fm", "hmi"); pass(2)
            assert(#told == 0)
            app("smartphone", "running"); pass(2)
            app("smartphone", "stopped"); pass(2)
            assert(#told == 1 and told[1].source)""")

    def test_input(self):
        """The input of the mixer that our source shares with the media player: it is open after a mute, a stick and a call"""
        self.steps("""
            files[STATE] = "running"
            app("smartphone", "running")
            run "listen"
            pass(2)
            mute(true); mute(false); pass(2)
            assert(radio.closed == 0)
            change "usb1"; radio.closed = 8; pass(2)
            assert(radio.closed == 8)
            change "audioApp1"; pass(2)
            assert(radio.closed == 0)
            signal("com.harman.service.AudioMixerManager", "interruptSrc", {source = "phone", action = "added"})
            radio.closed = 8; pass(2)
            signal("com.harman.service.AudioMixerManager", "interruptSrc", {source = "phone", action = "removed"}); pass(2)
            assert(radio.closed == 0)""")

    def test_urgent_sounds(self):
        """The interface hears of them before the phone does, whose pause is not the user's then"""
        self.steps("""
            run "listen"
            pass(1)
            told = {}
            signal("com.harman.service.AudioMixerManager", "interruptSrc", {source = "traffic", action = "added"})
            signal("com.harman.service.AudioMixerManager", "interruptSrc", {source = "traffic", action = "removed"})
            pass(1)
            assert(told[1].busy == true and told[2].busy == false and number "busy yes" == 1)""")


if __name__ == "__main__":
    unittest.main()
