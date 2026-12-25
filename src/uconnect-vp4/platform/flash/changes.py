"""Changes to the radio's own classes. Not for Python: see compiler.py, which describes change() and original().

SPDX-License-Identifier: GPL-2.0-or-later
"""
use("ancillary.Screens")
use("androidauto.AndroidAuto")
use("androidauto.AppAndroidAuto")
use("com.nfuzion.framework.global.Framework")
use("flash.display.Shape")
use("peripheral.Peripheral")


# ---- MainSupplement.swf ----
class _(change("peripheral.TaskBarManager")):
    """The apps"""

    def init(self):
        AndroidAuto.start()
        self.FEATURES["AndroidAuto"] = AppAndroidAuto()
        original()

    def populateVehicleFeatures(self):
        original()
        self.mFeatures.push(self.FEATURES["AndroidAuto"])


class _(change("peripheral.AppStateManager")):
    def branchNameFromSource(self, source):
        """The radio goes from the page of one source to that of the next. For its own apps with sound it would start one"""
        return Screens.MAIN_MEDIA if AndroidAuto.ours(source) else original(source)


class _(change("com.nfuzion.moduleLink.AudioManager")):
    """The phone's sound is one of the media sources as long as Android Auto runs"""

    @property
    def mediaSources(self):
        sources = original()
        if AndroidAuto.here():
            sources.unshift(AndroidAuto.SOURCE)
        return sources

    def onAudioManagerMessage(self, e):
        # The radio's own apps with sound have this source too, but with their name
        news = e.data.audioSource
        if news != None and news.source == AndroidAuto.SOURCE:
            app = news[AndroidAuto.SOURCE]          # as seen in the radio for ours: {"available": false}
            AndroidAuto.bare = app == None or app.name == None
        original(e)

    def isSOURCE_HTTPSTREAMER(self, source):
        return original(source) and not AndroidAuto.ours(source or self.source)

    def setSource(self, source):
        if source == AndroidAuto.SOURCE and AndroidAuto.here():
            AndroidAuto.press(126)                  # play: with the phone's music the radio changes the source
        else:
            original(source)

    def isSourceMedia(self, source):
        return original(source) or AndroidAuto.ours(source or self.source)

    def isSourceAvailable(self, source):
        return original(source) or AndroidAuto.here() and AndroidAuto.ours(source)

    def cacheLastSourceDomain(self, source):
        if not AndroidAuto.ours(source):            # or the radio would look for it when the phone is gone
            original(source)


# ---- MediaHomeScreen.swf ----
class _(change("screens.NA_EU.RES_640x480.MediaHomeScreen")):
    @protected
    def addListeners(self):
        original()
        AndroidAuto.start()
        AndroidAuto.shared.addEventListener(AndroidAuto.CHANGE, self.onAndroidAuto, False, 0, True)
        AndroidAuto.shared.addEventListener(AndroidAuto.TIME, self.onAndroidAutoTime, False, 0, True)

    @protected
    def removeListeners(self):
        original()
        AndroidAuto.shared.removeEventListener(AndroidAuto.CHANGE, self.onAndroidAuto)
        AndroidAuto.shared.removeEventListener(AndroidAuto.TIME, self.onAndroidAutoTime)

    def onAndroidAuto(self, e):
        self.onSources(None)
        if AndroidAuto.playing():
            self.showCurrentSource()

    def onAndroidAutoTime(self, e):
        """The sign on the button in the middle, the time, and the line that grows with it"""
        if not AndroidAuto.playing():
            return
        aa = AndroidAuto.shared
        time = self.assets.track_group.timeduration
        line = self.assets.track_group.playhead_scroller
        # The signs are named after what the player does: "play" looks like a pause
        self.assets.playpause_button.icon.gotoAndStop("play" if aa.plays else "pause")
        time.visible = aa.length > 0
        line.visible = aa.length > 0
        if aa.length > 0:
            time.text = AndroidAuto.clock(aa.seconds) + " / " + AndroidAuto.clock(aa.length)
            line.thumb.visible = False                  # the phone cannot be told to go to a place
            if line.getMaximum() != aa.length:
                line.setMaximum(aa.length)
            line.setProgress(Math.min(aa.seconds, aa.length))

    def updateSourceButton(self, button, type):
        mark = button.getChildByName("androidAuto")
        if type != AndroidAuto.SOURCE:
            if mark != None:
                mark.visible = False
            original(button, type)
            return
        if mark == None:
            mark = Shape()
            mark.name = "androidAuto"
            AndroidAuto.draw(mark, 23, 23, 34)
            button.addChild(mark)
        mark.visible = button.visible = True
        button.icon.visible = button.label.visible = False
        button.type = type
        button.setEnabled(True)
        button.setHighlight(AndroidAuto.playing())

    def setCurrentSourceIndex(self):
        if AndroidAuto.playing():
            self.mIndexSource = 0
        else:
            original()

    def showCurrentSource(self):
        original()
        if AndroidAuto.playing():
            self.showFullScreen(True)
            self.setMetaData(AndroidAuto.shared.album, AndroidAuto.song(), AndroidAuto.shared.artist)
            for button in [self.assets.seekbackward_button, self.assets.playpause_button, self.assets.seekforward_button]:
                button.setEnabled(True)
            self.onAndroidAutoTime(None)

    def onSourceClick(self, e):
        if e.data.type == AndroidAuto.SOURCE:
            if not AndroidAuto.playing():
                Peripheral.audioManager.setSource(AndroidAuto.SOURCE)
            AndroidAuto.open()
        else:
            original(e)

    def onPlayPauseClick(self, e):
        if AndroidAuto.playing():
            AndroidAuto.press(85)
        else:
            original(e)

    def onSeekForwardClick(self, e):
        if AndroidAuto.playing():
            AndroidAuto.press(87)
        else:
            original(e)

    def onSeekBackwardClick(self, e):
        if AndroidAuto.playing():
            AndroidAuto.press(88)
        else:
            original(e)

    # The radio winds its own player with these
    def onSeekForwardLongPress(self, e):
        if not AndroidAuto.playing():
            original(e)

    def onSeekBackwardLongPress(self, e):
        if not AndroidAuto.playing():
            original(e)

    def onSeekForwardStop(self, e):
        if not AndroidAuto.playing():
            original(e)

    def onSeekBackwardStop(self, e):
        if not AndroidAuto.playing():
            original(e)


# ---- StatusBar.swf ----
class _(change("screens.NA_EU.RES_640x480.StatusBar")):
    """The name of what is heard"""

    @protected
    def addListeners(self):
        original()
        AndroidAuto.start()
        AndroidAuto.shared.addEventListener(AndroidAuto.CHANGE, self.onAndroidAuto, False, 0, True)

    def onAndroidAuto(self, e):
        self.setStatusBarState("AndroidAuto")

    @property
    def mediaSourceDisplayText(self):
        return AndroidAuto.song() if AndroidAuto.playing() else original()

    @property
    def mediaErrorDisplayText(self):
        return AndroidAuto.song() if AndroidAuto.playing() else original()

    def setSourceDisplayStatus(self):
        original()
        if AndroidAuto.playing() and not self.shouldDisplayCallTime:
            self.mView.displaySourceStatus.gotoAndStop("usb")       # the radio's sign for the cable

    def onSongNameClick(self, e):
        if AndroidAuto.playing() and not self.shouldDisplayCallTime:
            AndroidAuto.open()
        else:
            original(e)
