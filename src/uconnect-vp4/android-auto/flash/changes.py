"""Changes to the radio's own classes. Not for Python: see compiler.py, which describes change() and original().

SPDX-License-Identifier: GPL-2.0-or-later
"""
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


class _(change("com.nfuzion.moduleLink.AudioManager")):
    """The phone's sound is one of the media sources as long as Android Auto runs"""

    @property
    def mediaSources(self):
        sources = original()
        if AndroidAuto.here():
            sources.unshift(AndroidAuto.SOURCE)
        return sources

    def onAudioManagerMessage(self, e):
        # For this source the radio expects the name of an app. It fails without, and stays with the source before
        news = e.data.audioSource
        if news != None and news.source == AndroidAuto.SOURCE and news[AndroidAuto.SOURCE] == None:
            news[AndroidAuto.SOURCE] = {"name": AndroidAuto.NAME}
        original(e)

    def isSourceMedia(self, source):
        return original(source) or AndroidAuto.ours(source or self.source)

    def isSourceAvailable(self, source):
        return original(source) or AndroidAuto.ours(source)

    def cacheLastSourceDomain(self, source):
        if not AndroidAuto.ours(source):            # or the radio would look for it when the phone is gone
            original(source)


# ---- MediaHomeScreen.swf ----
class _(change("screens.NA_EU.RES_640x480.MediaHomeScreen")):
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
            self.assets.playpause_button.icon.gotoAndStop("play")   # the sign of a player that plays: pause

    def onSourceClick(self, e):
        if e.data.type == AndroidAuto.SOURCE:
            if not AndroidAuto.playing():
                AndroidAuto.press(126)              # play: with the phone's music the radio changes the source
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
