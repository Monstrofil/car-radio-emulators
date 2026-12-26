"""The page for phones: what the user reads while there is no picture. Not for Python: see compiler.py.

SPDX-License-Identifier: GPL-2.0-or-later
A film of its own, Smartphone.swf. The picture of the phone is a window above it, down to the radio's bar with the apps.
"""
use("smartphone.Smartphone")
use("com.harman.framework.template.ScreenEnhanced")
use("com.nfuzion.framework.global.Framework")
use("flash.display.MovieClip")
use("flash.events.Event")
use("flash.events.MouseEvent")
use("flash.text.TextField")
use("flash.text.TextFormat")
use("skin.Skin")
package("smartphone")


class SmartphoneScreen(ScreenEnhanced):
    TEXTS = static({
        "none": ["No phone", "Connect a phone with a USB cable."],
        "nochip": ["No phone", "Connect a phone with a USB cable."],
        "found": ["Phone found", "It is changing over to the radio's screen."],
        "found slow": ["The phone does not change over", "Look at its screen, or unplug it and connect it again."],
        "connecting": ["Connecting to the phone", "Please wait."],
        "connecting slow": ["The phone does not answer", "Look at its screen: it may ask for your permission."],
        "running": ["Connected", "Waiting for the picture of the phone."],
        "refused": ["Connection refused", "Look at the phone, or unplug it and connect it again."],
        "ended": ["The phone has left the radio's screen", "It is still plugged in."],
        "unplugged": ["Phone unplugged", "Connect it again to go on."],
        "socket": ["Not at this socket", "An iPhone must be plugged into the radio's other USB socket, without a hub."],
    })
    head = None
    line = None
    hint = None
    button = None                                   # another try with the phone that is there
    label = None

    def __init__(self):
        self.mView = MovieClip()
        super().__init__()
        Smartphone.draw(self.mView, 320, 125, 90)
        self.head = self.text(190, 30)
        self.line = self.text(240, 26)
        self.hint = self.text(280, 19)
        self.button = MovieClip()
        g = self.button.graphics
        g.lineStyle(2, 0x58a8e8)
        g.beginFill(0x20262c)
        g.drawRoundRect(210, 322, 220, 56, 16, 16)
        g.endFill()
        self.mView.addChild(self.button)
        self.label = self.text(334, 24)
        self.label.height = 36
        self.label.mouseEnabled = False             # the finger is for the button below

    def text(self, y, size):
        field = TextField()
        field.x = 40
        field.y = y
        field.width = 560
        field.height = 80
        field.multiline = field.wordWrap = True
        field.selectable = False
        field.defaultTextFormat = TextFormat("_sans", size, 0xffffff, None, None, None, None, None, "center")
        field.text = " "
        Skin.style.applyFont(field, Skin.style.currentTheme.FONT_PRIMARY)
        self.mView.addChild(field)
        return field

    @protected
    @override
    def addListeners(self) -> void:
        super().addListeners()
        Smartphone.shared.addEventListener(Smartphone.CHANGE, self.onNews, False, 0, True)
        self.button.addEventListener(MouseEvent.CLICK, self.onAgain, False, 0, True)

    @protected
    @override
    def removeListeners(self) -> void:
        super().removeListeners()
        Smartphone.shared.removeEventListener(Smartphone.CHANGE, self.onNews)
        self.button.removeEventListener(MouseEvent.CLICK, self.onAgain)

    @protected
    @override
    def initScreen(self) -> void:
        super().initScreen()
        self.onNews()

    def onNews(self, e=None):
        state = Smartphone.shared.state
        texts = SmartphoneScreen.TEXTS[state + " slow"] if Smartphone.shared.slow else None
        texts = texts or SmartphoneScreen.TEXTS[state]
        self.head.text = Smartphone.name()
        self.line.text = texts[0]
        self.hint.text = texts[1]
        if state == "none" or state == "nochip":    # which phones this radio takes
            apple = Smartphone.shared.phones["apple"]
            if apple == None:
                self.hint.text = "Connect an Android phone with a USB cable."
            elif apple == "nochip":
                self.hint.text = "Connect an Android phone with a USB cable. An iPhone only plays music here: the radio's chip for it does not answer."
        self.button.visible = state == "ended" or state == "refused"
        self.label.text = "Start again" if self.button.visible else " "

    def onAgain(self, e):
        Smartphone.again()

    @protected
    @override
    def back(self, e: Event = None) -> void:
        Smartphone.shared.leave()
