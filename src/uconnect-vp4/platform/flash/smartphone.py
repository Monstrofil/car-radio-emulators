"""A phone's picture and sound as a part of the radio's interface. Not for Python: compiler.py makes code for the Flash player of it.

SPDX-License-Identifier: GPL-2.0-or-later
These classes go into MainSupplement.swf, where the radio keeps what all of its screens share.
The interface says who sees what; a receiver and its radio.lua do it. There may be two, for phones of two kinds: "android" and
"apple". Each says so with all that it tells, and does only what is said to its kind. A call of "smartphone" to the
interface's D-Bus service arrives here as it is, and what send() sends leaves as the signal "smartphone" of the same service.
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
package("smartphone")


class Smartphone(EventDispatcher):
    shared = static(None)
    NAME = static("Android Auto")
    ENTRY = static("Android Auto")            # of the apps: in two lines, one is too narrow for it
    PAGE = static("Smartphone.swf")                # beside the radio's screens
    SOURCE = static("audioApp1")                    # what the radio calls the source of sound, see radio.lua
    CHANGE = static("Smartphone.change")           # the phone's state or its song
    TIME = static("Smartphone.time")               # how far the song is
    EMERGENCY = static("mainbackground/menu/emergencycall")
    APP = static("smartphone")                      # and under which name radio.lua has it in the radio's list
    bare = static(True)                             # SOURCE is not one of the radio's own apps
    last = static(False)                            # of all media sources it was the last one
    asRadio = static(False)                         # a page of the radio is looked at while the phone plays, see looks()

    RANK = static({"none": 0, "nochip": 0, "unplugged": 1, "socket": 2, "refused": 3, "ended": 3, "found": 4, "connecting": 4, "running": 5})

    phones = None                                   # the state of each kind, once its receiver has told it
    phone = "android"                               # the kind that is shown
    state = "none"                                  # of that one: see show.c
    slow = False                                    # nothing new for a while
    title = ""                                      # of the music, if known
    artist = ""
    album = ""
    length = 0                                      # seconds; 0: not known
    seconds = 0
    plays = False
    wanted = True                                   # its music, by the user: no longer when he pauses it. Not known after a start: then yes
    lent = False                                    # an iPhone has the sound for a while, for a call or the assistant
    broken = False                                  # the music by another reason than the user
    urgent = False                                  # something of the radio goes before all other sound
    calling = "none"                                # a call that the phone has by itself: none, incoming, active, hold
    talks = False                                   # the phone's assistant listens or speaks
    called = False                                  # the page was opened for one of these
    accepted = False                                # the user has closed the page with the warning at the start
    due = False                                     # a phone has come: show the page once
    before = None                                   # the screen from which the page was opened
    told = ""
    bar = False
    looks = None                                    # timers
    waits = None
    leaves = None
    bars = None
    rests = None
    resumes = None

    def __init__(self):
        super().__init__()
        self.phones = {}
        self.looks = Timer(300)
        self.waits = Timer(15000, 1)
        self.leaves = Timer(5000, 1)
        self.bars = Timer(2500, 1)
        self.rests = Timer(3000, 1)
        self.resumes = Timer(1500, 6)
        self.looks.addEventListener(TimerEvent.TIMER, self.look)
        self.waits.addEventListener(TimerEvent.TIMER, self.onSlow)
        self.leaves.addEventListener(TimerEvent.TIMER, self.onLeave)
        self.bars.addEventListener(TimerEvent.TIMER, self.onBar)
        self.rests.addEventListener(TimerEvent.TIMER, self.onRest)
        self.resumes.addEventListener(TimerEvent.TIMER, self.onResume)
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
        """Before the first use of "shared": the bars come in any order"""
        if Smartphone.shared == None:
            Smartphone.shared = Smartphone()

    @staticmethod
    def here():
        """A phone is connected and can play"""
        return Smartphone.shared != None and Smartphone.shared.state == "running"

    @staticmethod
    def ours(source):
        """Also for a moment after the phone has gone, until the radio plays something else"""
        return source == Smartphone.SOURCE and Smartphone.bare

    @staticmethod
    def playing():
        """It has the radio's sound, also while it pauses"""
        return Smartphone.here() and (Smartphone.asRadio or Smartphone.ours(Peripheral.audioManager.source))

    @staticmethod
    def sounds():
        return Smartphone.playing() and Smartphone.shared.plays

    @staticmethod
    def looks():
        """A page of the radio draws itself by the source that plays. While that is the phone it is told the radio's last one. To be
        called before; afterwards asRadio gets back what this returns"""
        was = Smartphone.asRadio
        Smartphone.asRadio = Smartphone.playing()
        return was

    @staticmethod
    def toRadio():
        """The user does something with a station: now the radio is meant to be heard"""
        if Smartphone.playing():
            Peripheral.audioManager.setSource(Peripheral.audioManager.lastRadioSource)

    @staticmethod
    def song():
        return Smartphone.shared.title or Smartphone.name()

    @staticmethod
    def name():
        return "CarPlay" if Smartphone.shared.phone == "apple" else Smartphone.NAME

    @staticmethod
    def open():
        Framework.popupManager.exit()
        Smartphone.shared.called = False           # the user wants to stay there
        Smartphone.shared.show()

    @staticmethod
    def press(key):
        """A key for the phone, by Android's codes"""
        Smartphone.shared.order('"key":' + String(key))

    @staticmethod
    def again():
        """Another session with a phone that is still plugged in"""
        Smartphone.shared.order('"start":true')

    @staticmethod
    def clock(seconds):
        rest = int(seconds % 60)
        return String(int(seconds / 60)) + (":0" if rest < 10 else ":") + String(rest)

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
        Connection.share().span.send('{"Type":"EmitSignal","packet":{"smartphone":{' + text + '}}}')

    def order(self, text):
        """To the receiver of the phone that is shown"""
        self.send(text + ',"phone":"' + self.phone + '"')

    def hello(self, e=None):
        """After a start: radio.lua answers with the state"""
        self.told = ""
        self.send('"hello":true')

    def onRequest(self, e):
        what = e.data.smartphone
        if what == None:
            return
        kind = what.phone or "android"
        if what.busy != None and what.busy != self.urgent:      # of the radio, so for both kinds
            self.urgent = what.busy
            self.interrupt()
        if what.source:                             # it is another one than the radio's interface believes
            Peripheral.audioManager.getSource()
        if what.state != None:
            self.onState(kind, what.state)
        if what.ask:                                # radio.lua has just started: it may have missed the first hello
            self.hello()
        if kind != self.phone:                      # the rest is about a session, and there is one at a time
            self.look()
            return
        if what.song != None:
            if what.song.title != self.title:
                self.seconds = 0                    # how far it is comes a little later
            self.title = what.song.title or ""
            self.artist = what.song.artist or ""
            self.album = what.song.album or ""
            self.length = what.song.length or 0
            self.dispatchEvent(Event(Smartphone.CHANGE))
        if what.play != None:
            played = self.plays
            self.plays = what.play.state == "playing"
            if self.lent != (what.play.state == "lent"):
                self.lent = not self.lent
                self.interrupt()
            if self.plays:
                self.wanted = True
                self.rests.reset()
                self.resumes.reset()
            elif played and what.play.state == "paused":
                self.rest()
            self.seconds = what.play.seconds or 0
            self.dispatchEvent(Event(Smartphone.TIME))
        if what.call != None:                       # over the radio's own Bluetooth the radio shows it by itself
            self.onCall(what.call.state if what.call.where == "phone" else "none")
        if what.voice != None and what.voice != self.talks:
            self.talks = what.voice
            if self.phone == "android":             # an iPhone only means the page by it
                self.rests.reset()
                if not self.talks and not self.plays:   # it may have been told to stop the music
                    self.rest()
            self.lend() if self.talks else self.giveBack()
        if what.leave:
            self.leave()
        if what.turn:                               # a button for both ways, and "no" to a call
            if self.calling == "incoming":
                Smartphone.press(6)
            elif self.onPage():
                self.leave()
            elif not self.taken():
                Smartphone.open()
        self.look()

    def onState(self, kind, state):
        """Of two phones the one is shown that has more to show"""
        if Smartphone.RANK[state] == None:          # of a receiver that is newer than this
            return
        self.phones[kind] = state
        other = "apple" if self.phone == "android" else "android"
        now = self.phones[self.phone] or "none"
        then = self.phones[other] or "none"
        if Smartphone.RANK[then] > Smartphone.RANK[now]:
            self.phone = other
            self.change(then, True)
        else:
            self.change(now, False)

    def change(self, state, another):
        if state == self.state and not another:
            return
        came = another or Smartphone.RANK[self.state] < 3           # not another try with the phone that is there
        was = self.busy()
        self.state = state
        self.slow = False
        self.waits.reset()
        self.leaves.reset()
        if self.rests.running:                      # the user has paused it just before
            self.onRest(None)
        self.rests.reset()
        self.resumes.reset()
        if another or not self.busy():              # nothing of the other phone, whose receiver may have died in a call
            self.title = self.artist = self.album = ""
            self.length = 0
            self.plays = self.called = self.talks = self.lent = False
            self.calling = "none"
        if self.busy():
            if came:                                # with any state: those that are over at once are not told
                self.due = True
            if state != "running":
                self.waits.start()
            elif another:
                self.hello()                        # what it has said until now was not for the phone that was shown
        else:
            self.due = False
        if state == "unplugged" or state == "none" or was and Smartphone.RANK[state] < 3:
            self.leaves.start()
        self.broken = False
        if state == "running" and self.wanted:
            self.resumes.start()
        if Peripheral.hardControls != None:
            Peripheral.hardControls.onSmartphone()
        # Not as an event of the radio's sources: with one of these it goes to the page of the present source
        self.dispatchEvent(Event(Smartphone.CHANGE))

    def onCall(self, state):
        if state == self.calling:
            return
        self.calling = state
        self.interrupt()
        if state == "incoming":
            self.lend()
        elif state == "none":
            self.giveBack()

    def lend(self):
        """The phone shows a call that comes in, with buttons, or its assistant. The page opens for that ..."""
        if self.state == "running" and not self.onPage():
            self.due = True
            self.called = True

    def giveBack(self):
        """... and goes when it is over"""
        if not self.called or self.talks or self.calling != "none":
            return
        self.called = False
        if self.due:
            self.due = False                        # there was no room for it
        else:
            self.leave()

    def interrupted(self):
        """There is another reason than the user for a pause"""
        return self.urgent or self.lent or self.talks and self.phone == "android" or self.calling != "none"

    def interrupt(self):
        """That begins or ends. What it was that paused is known only a moment after the pause. At the end the phone may play by itself, or
        not: when its session was not there at the beginning"""
        self.rests.reset()
        self.resumes.reset()
        self.broken = True
        if not self.interrupted() and self.state == "running" and self.wanted and not self.plays:
            self.resumes.start()

    def rest(self):
        """It pauses, and has the radio's sound"""
        self.rests.reset()
        if Smartphone.playing() and not self.interrupted():
            self.rests.start()

    def onRest(self, e):
        self.wanted = False
        self.look()

    def onResume(self, e):
        """The radio was off, or started anew, and its source is still the phone: it plays on, as a stick does. A phone that has just
        come may take no keys yet, so more than once. But not soon again: an iPhone has one key for play and pause. After a call it
        gets time to go on by itself"""
        n = self.resumes.currentCount
        if self.plays or self.interrupted() or not Smartphone.playing():
            self.resumes.reset()
        elif n == 1 and not (self.broken and self.phone == "apple") or n == 3 or n == 6:
            Smartphone.press(126)

    def busy(self):
        return self.state == "found" or self.state == "connecting" or self.state == "running"

    def onSlow(self, e):
        if self.slow:                               # the phone never came back after its change
            self.leave()
            return
        self.slow = True
        if self.state == "found":
            self.waits.reset()
            self.waits.start()
        self.dispatchEvent(Event(Smartphone.CHANGE))

    # ---- what is seen ----
    def onAccept(self, e):
        self.accepted = True
        Peripheral.audioSettings.addEventListener(AudioEvent.VOLUME, self.onVolume)

    def onPage(self):
        return Framework.structure.currentBranch == Smartphone.PAGE

    def taken(self):
        """The screen is off, or there is something that nobody may cover"""
        now = Framework.structure.currentBranch
        return now == Screens.DISPLAY_OFF or now == Screens.SCREEN_CAMERA or now == Smartphone.EMERGENCY

    def show(self):
        """The camera or a call can come over the page and go again: "before" stays what it was then"""
        if not self.onPage() and not self.taken():
            self.before = Framework.structure.currentBranch
        Framework.structure.goto(Smartphone.PAGE)

    def leave(self):
        """Not with the radio's back(): the screen it shows after its start is not always in its history. Nor to the media page while a
        station plays, as after the phone has gone: that page would choose one of its own sources, and mostly there is none"""
        if not self.onPage():
            return
        to = self.before or Screens.MAIN_MEDIA
        source = Peripheral.audioManager.source
        if to == Screens.MAIN_MEDIA and Peripheral.audioManager.isSourceRadio(source):
            to = Peripheral.appStateManager.branchNameFromSource(source)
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
        if self.due and self.accepted and Peripheral.taskBarManager.ready:
            if Framework.structure.currentBranch == Screens.DISPLAY_OFF:    # the user wants it dark
                self.due = self.called = False
            elif Framework.popupManager.active == -1 and not self.taken():  # else after the camera or the popup
                self.due = False
                self.show()
        page = self.onPage()
        text = '"page":' + String(page) + ',"free":' + String(page and Framework.popupManager.active == -1)
        text += ',"bar":' + String(self.bar) + ',"wanted":' + String(self.wanted)
        if text + self.phone != self.told:
            self.told = text + self.phone
            self.order(text)


class AppSmartphone(App):
    """The entry on the page of the apps; it can be dragged into the bar below, as the others"""

    def __init__(self):
        super().__init__()
        self.id = "Smartphone"

    @override
    @property
    def cp(self) -> IApp:
        return AppSmartphone()

    @override
    @property
    def label(self) -> String:
        return Smartphone.ENTRY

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
            Smartphone.draw(mark, place.x + place.width / 2, place.y + place.height / 2, place.height * 0.95)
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
        Smartphone.shared.addEventListener(Smartphone.CHANGE, self.onNews, False, 0, True)
        super().addListeners()

    @override
    def removeListeners(self) -> void:
        Framework.structure.removeEventListener(StructureEvent.AFTER_GOTO, self.onNews)
        Smartphone.shared.removeEventListener(Smartphone.CHANGE, self.onNews)
        super().removeListeners()

    def onNews(self, e):
        self.refresh()

    @override
    def press(self) -> void:
        Smartphone.open()

    @override
    def refresh(self) -> void:
        self.updateLocale()
        self.button.setEnabled(Smartphone.RANK[Smartphone.shared.state] > 1)
        self.updateHighlight()

    @override
    def updateLocale(self) -> void:
        Text.format(self.button.label, Smartphone.ENTRY)

    @override
    def updateHighlight(self) -> void:
        self.button.setHighlight(Smartphone.shared.onPage())
