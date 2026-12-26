"""Changes to the radio's own classes. Not for Python: see compiler.py, which describes change() and original().

SPDX-License-Identifier: GPL-2.0-or-later
"""
use("Global")
use("ancillary.Screens")
use("smartphone.Smartphone")
use("smartphone.AppSmartphone")
use("com.harman.moduleLinkAPI.TunerSeek")
use("com.nfuzion.framework.global.Framework")
use("com.nfuzion.moduleLinkAPI.TunerRegion")
use("events.HardControlEvent")
use("flash.display.Shape")
use("flash.events.TimerEvent")
use("flash.utils.Timer")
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


class _(change("apps.AppRadio")):
    """With a stick the radio plays as soon as its page is opened. Here that would end the phone's music for a look at a page: the
    first touch opens it, the second one is for the sound. All that one does there with a station is so too, see FMHomeScreen"""

    def press(self):
        radio = Peripheral.audioManager.lastRadioSource
        there = Framework.mapping.getDomain(Framework.structure.currentBranch) == Screens.DOMAIN_TUNER
        if there or not Smartphone.sounds() or Global.market != TunerRegion.NORTH_AMERICA:
            original()                             # elsewhere the radio has another page, which was never seen here
        elif radio == Peripheral.audioManager.SOURCE_SAT:
            Framework.popupManager.exit()
            Framework.structure.goto(Screens.MAIN_SAT)
        elif radio == Peripheral.audioManager.SOURCE_FM or radio == Peripheral.audioManager.SOURCE_AM:
            Framework.popupManager.exit()
            Framework.structure.goto(Screens.MAIN_FM, {"source": radio, "_back": False})
        else:
            original()


class _(change("apps.AppPhone")):
    def press(self):
        """Without a telephone at the radio's own Bluetooth: the phone at the cable, and not the question for another one"""
        phone = Peripheral.bluetooth.currentHFPDevice
        if (Smartphone.here() and not (phone != None and phone.HfpConnected) and not self.isEmergencyCall()
                and not Peripheral.appStateManager.isAssistAppRunningInBkgd()):
            Smartphone.open()
        else:
            original()


class _(change("peripheral.HardControls")):
    """The knob for stations: the phone's songs, as those of a stick"""

    def onSmartphone(self):
        """The radio looks at it when the source changes. After the ignition that is before the phone's session begins"""
        self.onSource(None)

    def enableICSMedia(self):
        if not Smartphone.playing():
            return original()
        if self.mediaICSEnabled:
            return False
        self.mediaICSEnabled = True
        self.addEventListener(HardControlEvent.VERTICAL_SCROLL, self.onTuneKnob, False, -1000)
        return True

    def onTuneKnob(self, e):
        if not Smartphone.playing():
            original(e)
            return
        steps = int(e.data)
        while steps != 0:
            Smartphone.press(87 if steps > 0 else 88)
            steps += -1 if steps > 0 else 1


class _(change("com.harman.moduleLink.AppManager")):
    def appMgrMessageHandler(self, e):
        """radio.lua puts the phone among the apps only for the sake of the radio's list of sources"""
        news = e.data.operStatus
        if news == None or news.appId != Smartphone.APP:
            original(e)


class _(change("com.nfuzion.moduleLink.AudioManager")):
    """The phone's sound is one of the media sources as long as there is a session"""

    @property
    def source(self):
        return self.lastRadioSource if Smartphone.asRadio else original()

    @property
    def lastMediaSource(self):
        """Where the page of the media goes: also instead of a source that is not there"""
        source = original()
        if Smartphone.here() and (Smartphone.last or not self.isSourceAvailable(source) and not self.isSourceMedia(self.source)):
            return Smartphone.SOURCE
        return source

    @property
    def mediaSources(self):
        sources = original()
        if Smartphone.here():
            sources.unshift(Smartphone.SOURCE)
        return sources

    def onAudioManagerMessage(self, e):
        # The radio's own apps with sound have this source too, but with their name. Without any it is {"available": false}: when such an
        # app stops, that comes before the change of the source, which is still that app's then
        news = e.data.audioSource
        all = e.data.availableAudioSources or e.data.getAvailableAudioSources
        if all == None and news != None and news.source == Smartphone.SOURCE:
            all = news
        if all != None:
            app = all[Smartphone.SOURCE]
            if app != None and app.name != None:
                Smartphone.bare = app.appId == Smartphone.APP
        original(e)

    def isSOURCE_HTTPSTREAMER(self, source):
        return original(source) and not Smartphone.ours(source or self.source)

    def setSource(self, source):
        if source == Smartphone.SOURCE and Smartphone.here():
            Smartphone.press(126)                  # play: with the phone's music the radio changes the source
        elif not Smartphone.asRadio:
            original(source)

    def isSourceMedia(self, source):
        return original(source) or Smartphone.ours(source or self.source)

    def isSourceAvailable(self, source):
        return Smartphone.here() if Smartphone.ours(source) else original(source)

    def cacheLastSourceDomain(self, source):
        if Smartphone.ours(source):                # not in the radio's own: it would look for it when the phone is gone
            Smartphone.last = True
            return
        if self.isSourceMedia(source):
            Smartphone.last = False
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
            for button in [self.assets.seekbackward_button, self.assets.playpause_button, self.assets.seekforward_button,
                           self.assets.browse_button]:
                button.setEnabled(True)
            self.onSmartphoneTime(None)

    def onSourceClick(self, e):
        if e.data.type == Smartphone.SOURCE:
            if not Smartphone.playing():
                Peripheral.audioManager.setSource(Smartphone.SOURCE)
            Smartphone.open()
        else:
            original(e)

    def onBrowseClick(self, e):
        """The radio has no lists of the phone, the phone's page does"""
        if Smartphone.playing():
            Smartphone.open()
        else:
            original(e)

    # News of the radio's own player, which has nothing to do with what is shown
    def onTransportChange(self, e):
        if not Smartphone.playing():
            original(e)

    def onDeviceActive(self, e):
        if not Smartphone.playing():
            original(e)

    def onMediaUnplayable(self, e):
        if not Smartphone.playing():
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


# ---- FMHomeScreen.swf, SatHomeScreen.swf ----
class _(change("screens.NA_EU.RES_640x480.FMHomeScreen")):
    """While the phone plays: the radio's last station, and neither AM nor FM is marked"""
    later = None                                    # a timer

    @protected
    def initScreen(self):
        was = Smartphone.looks()
        try:
            original()
        except Error as wrong:
            Smartphone.asRadio = was
            raise wrong
        Smartphone.asRadio = was

    def onStationInfo(self, e):
        was = Smartphone.looks()
        try:
            original(e)
        except Error as wrong:
            Smartphone.asRadio = was
            raise wrong
        Smartphone.asRadio = was

    def onStationStereo(self, e):
        was = Smartphone.looks()
        try:
            original(e)
        except Error as wrong:
            Smartphone.asRadio = was
            raise wrong
        Smartphone.asRadio = was

    def updateHDIconStatus(self):
        was = Smartphone.looks()
        try:
            original()
        except Error as wrong:
            Smartphone.asRadio = was
            raise wrong
        Smartphone.asRadio = was

    def updateSPS(self, channel):
        was = Smartphone.looks()
        try:
            original(channel)
        except Error as wrong:
            Smartphone.asRadio = was
            raise wrong
        Smartphone.asRadio = was

    def onPresetButtonLongPress(self, e):
        was = Smartphone.looks()
        try:
            original(e)
        except Error as wrong:
            Smartphone.asRadio = was
            raise wrong
        Smartphone.asRadio = was

    def highlightModeButton(self, mode):
        original(mode)
        if Smartphone.playing():
            self.assets.group_sources.button_am.setHighlight(False)
            self.assets.group_sources.button_fm.setHighlight(False)

    def onSourceCLICK(self, e):
        if e.data.name == "button_sxm" and Smartphone.playing():
            Peripheral.audioManager.setSource(Peripheral.audioManager.SOURCE_SAT)      # its page alone would not
        original(e)

    def onPresetButtonClick(self, e):
        Smartphone.toRadio()
        original(e)

    def onTunerSeekUpButtonPress(self, e):
        self.seekLater(self.seekUp) if Smartphone.playing() else original(e)

    def onTunerSeekDownButtonPress(self, e):
        self.seekLater(self.seekDown) if Smartphone.playing() else original(e)

    def screenOut(self):
        if self.later != None:
            self.later.reset()
        original()

    def seekLater(self, how):
        """The tuner forgets a search that begins while the source changes"""
        Smartphone.toRadio()
        self.later = Timer(1500, 1)
        self.later.addEventListener(TimerEvent.TIMER, how)
        self.later.start()

    def seekUp(self, e):
        self.seek(TunerSeek.sAUTO_UP)

    def seekDown(self, e):
        self.seek(TunerSeek.sAUTO_DOWN)

    def seek(self, way):
        source = Peripheral.audioManager.source
        if source == Peripheral.audioManager.SOURCE_FM or source == Peripheral.audioManager.SOURCE_AM:
            Peripheral.tuner.setSeekPress(way)
            Peripheral.tuner.setSeekRelease()

    def onTune(self, e):
        Smartphone.toRadio()
        original(e)

    def onBrowse(self, e):
        Smartphone.toRadio()
        original(e)


class _(change("screens.NA_EU.RES_640x480.SatHomeScreen")):
    """The same. This page takes the sound by itself when it opens"""

    @protected
    def initScreen(self):
        was = Smartphone.looks()
        try:
            original()
        except Error as wrong:
            Smartphone.asRadio = was
            raise wrong
        Smartphone.asRadio = was

    def onSourceCLICK(self, e):
        if e.data.name == "button_sxm":
            Smartphone.toRadio()
        original(e)

    def onPresetButtonClick(self, e):
        Smartphone.toRadio()
        original(e)

    def onSatSeekUpButtonPress(self, e):
        Smartphone.toRadio()
        original(e)

    def onSatSeekDownButtonPress(self, e):
        Smartphone.toRadio()
        original(e)

    def onTune(self, e):
        Smartphone.toRadio()
        original(e)

    def onBrowse(self, e):
        Smartphone.toRadio()
        original(e)

    def onReplay(self, e=None):
        Smartphone.toRadio()
        original(e)

    def onPlayPause(self, e):
        Smartphone.toRadio()
        original(e)

    def onLive(self, e):
        Smartphone.toRadio()
        original(e)

    def onReplaySeekBackward(self, e):
        Smartphone.toRadio()
        original(e)

    def onReplaySeekForward(self, e):
        Smartphone.toRadio()
        original(e)

    def onTraffic(self, e):
        Smartphone.toRadio()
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

    def isBranchAudioRelated(self, branch):
        """There the bar says nothing, as the page does. The radio's pages do not say what the phone plays"""
        page = branch or Framework.structure.currentBranch
        return original(branch) and (page == Screens.MAIN_MEDIA or not Smartphone.playing())

    def onSongNameClick(self, e):
        if Smartphone.playing() and not self.shouldDisplayCallTime:
            Smartphone.open()
        else:
            original(e)
