"""Changes to the radio's own classes. Not for Python: see compiler.py, which describes change() and original().

SPDX-License-Identifier: GPL-2.0-or-later
"""
use("ancillary.Screens")
use("smartphone.Smartphone")
use("smartphone.AppSmartphone")
use("com.nfuzion.framework.global.Framework")
use("flash.display.Shape")
use("peripheral.Peripheral")


# ---- MainSupplement.swf ----
class _(change("peripheral.TaskBarManager")):
    """The apps"""

    def init(self):
        Smartphone.start()
        self.FEATURES["Smartphone"] = AppSmartphone()
        original()

    def populateVehicleFeatures(self):
        original()
        self.mFeatures.push(self.FEATURES["Smartphone"])


class _(change("peripheral.AppStateManager")):
    def branchNameFromSource(self, source):
        """The radio goes from the page of one source to that of the next. For its own apps with sound it would start one"""
        return Screens.MAIN_MEDIA if Smartphone.ours(source) else original(source)


class _(change("com.nfuzion.moduleLink.AudioManager")):
    """The phone's sound is one of the media sources as long as there is a session"""

    @property
    def mediaSources(self):
        sources = original()
        if Smartphone.here():
            sources.unshift(Smartphone.SOURCE)
        return sources

    def onAudioManagerMessage(self, e):
        # The radio's own apps with sound have this source too, but with their name
        news = e.data.audioSource
        if news != None and news.source == Smartphone.SOURCE:
            app = news[Smartphone.SOURCE]          # as seen in the radio for ours: {"available": false}
            Smartphone.bare = app == None or app.name == None
        original(e)

    def isSOURCE_HTTPSTREAMER(self, source):
        return original(source) and not Smartphone.ours(source or self.source)

    def setSource(self, source):
        if source == Smartphone.SOURCE and Smartphone.here():
            Smartphone.press(126)                  # play: with the phone's music the radio changes the source
        else:
            original(source)

    def isSourceMedia(self, source):
        return original(source) or Smartphone.ours(source or self.source)

    def isSourceAvailable(self, source):
        return original(source) or Smartphone.here() and Smartphone.ours(source)

    def cacheLastSourceDomain(self, source):
        if not Smartphone.ours(source):            # or the radio would look for it when the phone is gone
            original(source)


# ---- MediaHomeScreen.swf ----
class _(change("screens.NA_EU.RES_640x480.MediaHomeScreen")):
    @protected
    def addListeners(self):
        original()
        Smartphone.start()
        Smartphone.shared.addEventListener(Smartphone.CHANGE, self.onSmartphone, False, 0, True)
        Smartphone.shared.addEventListener(Smartphone.TIME, self.onSmartphoneTime, False, 0, True)

    @protected
    def removeListeners(self):
        original()
        Smartphone.shared.removeEventListener(Smartphone.CHANGE, self.onSmartphone)
        Smartphone.shared.removeEventListener(Smartphone.TIME, self.onSmartphoneTime)

    def onSmartphone(self, e):
        self.onSources(None)
        if Smartphone.playing():
            self.showCurrentSource()

    def onSmartphoneTime(self, e):
        """The sign on the button in the middle, the time, and the line that grows with it"""
        if not Smartphone.playing():
            return
        aa = Smartphone.shared
        time = self.assets.track_group.timeduration
        line = self.assets.track_group.playhead_scroller
        # The signs are named after what the player does: "play" looks like a pause
        self.assets.playpause_button.icon.gotoAndStop("play" if aa.plays else "pause")
        time.visible = aa.length > 0
        line.visible = aa.length > 0
        if aa.length > 0:
            time.text = Smartphone.clock(aa.seconds) + " / " + Smartphone.clock(aa.length)
            line.thumb.visible = False                  # the phone cannot be told to go to a place
            if line.getMaximum() != aa.length:
                line.setMaximum(aa.length)
            line.setProgress(Math.min(aa.seconds, aa.length))

    def updateSourceButton(self, button, type):
        mark = button.getChildByName("smartphone")
        if type != Smartphone.SOURCE:
            if mark != None:
                mark.visible = False
            original(button, type)
            return
        if mark == None:
            mark = Shape()
            mark.name = "smartphone"
            Smartphone.draw(mark, 23, 23, 34)
            button.addChild(mark)
        mark.visible = button.visible = True
        button.icon.visible = button.label.visible = False
        button.type = type
        button.setEnabled(True)
        button.setHighlight(Smartphone.playing())

    def setCurrentSourceIndex(self):
        if Smartphone.playing():
            self.mIndexSource = 0
        else:
            original()

    def showCurrentSource(self):
        original()
        if Smartphone.playing():
            self.showFullScreen(True)
            self.setMetaData(Smartphone.shared.album, Smartphone.song(), Smartphone.shared.artist)
            for button in [self.assets.seekbackward_button, self.assets.playpause_button, self.assets.seekforward_button]:
                button.setEnabled(True)
            self.onSmartphoneTime(None)

    def onSourceClick(self, e):
        if e.data.type == Smartphone.SOURCE:
            if not Smartphone.playing():
                Peripheral.audioManager.setSource(Smartphone.SOURCE)
            Smartphone.open()
        else:
            original(e)

    def onPlayPauseClick(self, e):
        if Smartphone.playing():
            Smartphone.press(85)
        else:
            original(e)

    def onSeekForwardClick(self, e):
        if Smartphone.playing():
            Smartphone.press(87)
        else:
            original(e)

    def onSeekBackwardClick(self, e):
        if Smartphone.playing():
            Smartphone.press(88)
        else:
            original(e)

    # The radio winds its own player with these
    def onSeekForwardLongPress(self, e):
        if not Smartphone.playing():
            original(e)

    def onSeekBackwardLongPress(self, e):
        if not Smartphone.playing():
            original(e)

    def onSeekForwardStop(self, e):
        if not Smartphone.playing():
            original(e)

    def onSeekBackwardStop(self, e):
        if not Smartphone.playing():
            original(e)


# ---- StatusBar.swf ----
class _(change("screens.NA_EU.RES_640x480.StatusBar")):
    """The name of what is heard"""

    @protected
    def addListeners(self):
        original()
        Smartphone.start()
        Smartphone.shared.addEventListener(Smartphone.CHANGE, self.onSmartphone, False, 0, True)

    def onSmartphone(self, e):
        self.setStatusBarState("Smartphone")

    @property
    def mediaSourceDisplayText(self):
        return Smartphone.song() if Smartphone.playing() else original()

    @property
    def mediaErrorDisplayText(self):
        return Smartphone.song() if Smartphone.playing() else original()

    def setSourceDisplayStatus(self):
        original()
        if Smartphone.playing() and not self.shouldDisplayCallTime:
            self.mView.displaySourceStatus.gotoAndStop("usb")       # the radio's sign for the cable

    def onSongNameClick(self, e):
        if Smartphone.playing() and not self.shouldDisplayCallTime:
            Smartphone.open()
        else:
            original(e)
