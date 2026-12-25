"""Android Auto as a part of the radio's interface. Not for Python: compiler.py makes code for the Flash player of it.

SPDX-License-Identifier: GPL-2.0-or-later
These classes go into MainSupplement.swf, where the radio keeps what all of its screens share.
The interface says who sees what; aa-receiver and radio.lua do it. A call of "androidAuto" to the interface's D-Bus
service arrives here as it is, and what tell() sends leaves as the signal "androidAuto" of the same service.
"""
use("C_Button_Settings")
use("ancillary.Screens")
use("apps.App")
use("apps.IApp")
use("com.nfuzion.framework.global.Framework")
use("com.nfuzion.moduleLink.Connection")
use("com.nfuzion.moduleLink.ConnectionEvent")
use("com.nfuzion.moduleLinkAPI.AudioEvent")
use("core.events.PopupManagerEvent")
use("core.events.StructureEvent")
use("core.utils.Text")
use("events.StartupEvent")
use("flash.display.MovieClip")
use("flash.display.Shape")
use("flash.events.Event")
use("flash.events.EventDispatcher")
use("flash.events.TimerEvent")
use("flash.utils.Timer")
use("peripheral.Peripheral")
package("androidauto")


class AndroidAuto(EventDispatcher):
    shared = static(None)
    NAME = static("Android Auto")
    PAGE = static("AndroidAuto.swf")                # beside the radio's screens
    SOURCE = static("audioApp1")                    # what the radio calls the source of sound, see radio.lua
    CHANGE = static("AndroidAuto.change")

    state = "none"                                  # from aa-receiver: see control.c
    slow = False                                    # nothing new for a while
    title = ""                                      # of the music, if known
    artist = ""
    album = ""
    accepted = False                                # the user has closed the page with the warning at the start
    due = False                                     # a phone has come: show the page once
    before = None                                   # the screen that was left for the page
    told = ""
    bar = False
    looks = None                                    # timers
    waits = None
    leaves = None
    bars = None

    def __init__(self):
        super().__init__()
        self.looks = Timer(300)
        self.waits = Timer(15000, 1)
        self.leaves = Timer(5000, 1)
        self.bars = Timer(2500, 1)
        self.looks.addEventListener(TimerEvent.TIMER, self.look)
        self.waits.addEventListener(TimerEvent.TIMER, self.onSlow)
        self.leaves.addEventListener(TimerEvent.TIMER, self.onLeave)
        self.bars.addEventListener(TimerEvent.TIMER, self.onBar)
        Framework.messenger.addEventListener(StartupEvent.ACCEPT, self.onAccept)
        for name in [StructureEvent.GOTO, StructureEvent.AFTER_GOTO]:
            Framework.structure.addEventListener(name, self.look)
        for name in [PopupManagerEvent.SHOW, PopupManagerEvent.ACTIVE, PopupManagerEvent.CLOSE, PopupManagerEvent.EMPTY]:
            Framework.popupManager.addEventListener(name, self.look)
        Connection.share().addEventListener(ConnectionEvent.HMI_REQUEST, self.onRequest)
        Connection.share().span.addEventListener(Event.CONNECT, self.hello)
        self.hello()
        self.looks.start()

    @staticmethod
    def start():
        if AndroidAuto.shared == None:
            AndroidAuto.shared = AndroidAuto()

    @staticmethod
    def here():
        """A phone is connected and can play"""
        return AndroidAuto.shared != None and AndroidAuto.shared.state == "running"

    @staticmethod
    def ours(source):
        return source == AndroidAuto.SOURCE and AndroidAuto.here()

    @staticmethod
    def playing():
        return AndroidAuto.ours(Peripheral.audioManager.source)

    @staticmethod
    def song():
        return AndroidAuto.shared.title or AndroidAuto.NAME

    @staticmethod
    def open():
        Framework.popupManager.exit()
        Framework.structure.goto(AndroidAuto.PAGE)

    @staticmethod
    def press(key):
        """A key for the phone, by Android's codes"""
        AndroidAuto.shared.send('"key":' + String(key))

    @staticmethod
    def draw(into, x, y, size):
        """A telephone with a steering wheel in it, around @x, @y"""
        g = into.graphics
        g.lineStyle(size * 0.07, 0xd8dce0)
        g.beginFill(0x20262c)
        g.drawRoundRect(x - size * 0.3, y - size * 0.5, size * 0.6, size, size * 0.18, size * 0.18)
        g.endFill()
        g.lineStyle(size * 0.05, 0x58a8e8)
        g.drawCircle(x, y - size * 0.05, size * 0.18)
        g.moveTo(x - size * 0.18, y - size * 0.05)
        g.lineTo(x + size * 0.18, y - size * 0.05)
        g.moveTo(x, y - size * 0.05)
        g.lineTo(x, y + size * 0.13)
        g.lineStyle(size * 0.05, 0xd8dce0)
        g.moveTo(x - size * 0.08, y + size * 0.36)
        g.lineTo(x + size * 0.08, y + size * 0.36)

    # ---- with radio.lua ----
    def send(self, text):
        Connection.share().span.send('{"Type":"EmitSignal","packet":{"androidAuto":{' + text + '}}}')

    def hello(self, e=None):
        """After a start: radio.lua answers with the state"""
        self.told = ""
        self.send('"hello":true')

    def onRequest(self, e):
        what = e.data.androidAuto
        if what == None:
            return
        if what.state != None:
            self.change(what.state)
        if what.song != None:
            self.title = what.song.title or ""
            self.artist = what.song.artist or ""
            self.album = what.song.album or ""
            self.dispatchEvent(Event(AndroidAuto.CHANGE))
        if what.leave:
            self.leave()
        if what.turn:                               # a button for both ways
            if self.onPage():
                self.leave()
            else:
                AndroidAuto.open()
        if what.ask:
            self.told = ""
        self.look()

    def change(self, state):
        if state == self.state:
            return
        before = self.state
        self.state = state
        self.slow = False
        self.waits.reset()
        self.leaves.reset()
        if state == "found" or state == "connecting":
            self.waits.start()
            if before != "found":
                self.due = True
        elif state != "running":
            self.due = False
            self.title = self.artist = self.album = ""
        if state == "unplugged" or state == "none":
            self.leaves.start()
        self.dispatchEvent(Event(AndroidAuto.CHANGE))
        # The list of the sources and their names have changed with it
        Peripheral.audioManager.dispatchEvent(AudioEvent(AudioEvent.AVAILABILITY))
        Peripheral.audioManager.dispatchEvent(AudioEvent(AudioEvent.SOURCE))

    def onSlow(self, e):
        if self.slow:                               # the phone never came back in the accessory mode
            self.change("none")
            return
        self.slow = True
        if self.state == "found":
            self.waits.reset()
            self.waits.start()
        self.dispatchEvent(Event(AndroidAuto.CHANGE))

    # ---- what is seen ----
    def onAccept(self, e):
        self.accepted = True
        Peripheral.audioSettings.addEventListener(AudioEvent.VOLUME, self.onVolume)

    def onPage(self):
        return Framework.structure.currentBranch == AndroidAuto.PAGE

    def leave(self):
        """Not with the radio's back(): the screen it shows after its start is not always in its history"""
        if not self.onPage():
            return
        to = self.before or Screens.MAIN_MEDIA
        if Framework.structure.historyIndexOf(to) >= 0:
            Framework.structure.returnTo(to)
        else:
            Framework.structure.goto(to)

    def onLeave(self, e):
        self.leave()

    def onVolume(self, e):
        """The radio shows the volume in the bar at the top, which the picture covers"""
        self.bar = True
        self.bars.reset()
        self.bars.start()
        self.look()

    def onBar(self, e):
        self.bar = False
        self.look()

    def look(self, e=None):
        """Says who has the screen when that is new. Also every 300 ms: not every way to a popup has an event"""
        now = Framework.structure.currentBranch
        if now != None and now != "" and now != AndroidAuto.PAGE and now != Screens.DISPLAY_OFF:
            self.before = now
        if self.due and self.accepted and Peripheral.taskBarManager.ready:
            self.due = False
            if now != AndroidAuto.PAGE and now != Screens.DISPLAY_OFF:      # off: the user wants it dark
                Framework.structure.goto(AndroidAuto.PAGE)
        page = self.onPage()
        text = '"page":' + String(page) + ',"free":' + String(page and Framework.popupManager.active == -1)
        text += ',"bar":' + String(self.bar)
        if text != self.told:
            self.told = text
            self.send(text)


class AppAndroidAuto(App):
    """The entry on the page of the apps; it can be dragged into the bar below, as the others"""

    def __init__(self):
        super().__init__()
        self.id = "AndroidAuto"

    @override
    @property
    def cp(self) -> IApp:
        return AppAndroidAuto()

    @override
    @property
    def label(self) -> String:
        return AndroidAuto.NAME

    @override
    @property
    def button(self) -> MovieClip:
        if self.mButton == None:
            made = C_Button_Settings()
            icon = made.icon
            place = icon.getBounds(icon)
            while icon.numChildren > 0:
                icon.removeChildAt(0)
            mark = Shape()
            AndroidAuto.draw(mark, place.x + place.width / 2, place.y + place.height / 2, place.height * 0.95)
            icon.addChild(mark)
            made.alwaysClick = True           # also when it is grey: the page says why
            self.mButton = made
        return self.mButton

    @override
    @button.setter
    def button(self, button: MovieClip) -> void:
        self.mButton = button

    @override
    @wave.setter
    def wave(self, on: Boolean) -> void:
        self.mButton.wave.visible = on and self.favorite

    @override
    @favorite.setter
    def favorite(self, on: Boolean) -> void:
        super().favorite = on
        super().adjustLabel(self.button.label)

    @override
    def addListeners(self) -> void:
        Framework.structure.addEventListener(StructureEvent.AFTER_GOTO, self.onNews, False, 0, True)
        AndroidAuto.shared.addEventListener(AndroidAuto.CHANGE, self.onNews, False, 0, True)
        super().addListeners()

    @override
    def removeListeners(self) -> void:
        Framework.structure.removeEventListener(StructureEvent.AFTER_GOTO, self.onNews)
        AndroidAuto.shared.removeEventListener(AndroidAuto.CHANGE, self.onNews)
        super().removeListeners()

    def onNews(self, e):
        self.refresh()

    @override
    def press(self) -> void:
        AndroidAuto.open()

    @override
    def refresh(self) -> void:
        self.updateLocale()
        self.button.setEnabled(AndroidAuto.shared.state != "none" and AndroidAuto.shared.state != "unplugged")
        self.updateHighlight()

    @override
    def updateLocale(self) -> void:
        Text.format(self.button.label, AndroidAuto.NAME)

    @override
    def updateHighlight(self) -> void:
        self.button.setHighlight(AndroidAuto.shared.onPage())
