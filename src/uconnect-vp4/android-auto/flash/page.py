"""The page of Android Auto: what the user reads while there is no picture. Not for Python: see compiler.py.

SPDX-License-Identifier: GPL-2.0-or-later
A film of its own, AndroidAuto.swf. The picture of the phone is a window above it, down to the radio's bar with the apps.
"""
use("androidauto.AndroidAuto")
use("com.harman.framework.template.ScreenEnhanced")
use("com.nfuzion.framework.global.Framework")
use("flash.display.MovieClip")
use("flash.events.Event")
use("flash.events.MouseEvent")
use("flash.text.TextField")
use("flash.text.TextFormat")
use("skin.Skin")
package("androidauto")


class AndroidAutoScreen(ScreenEnhanced):
    TEXTS = static({
        "none": ["No phone", "Connect an Android phone with a USB cable."],
        "found": ["Phone found", "Android Auto is starting."],
        "found slow": ["The phone does not start Android Auto", "Look at its screen, or unplug it and connect it again."],
        "connecting": ["Connecting to the phone", "Please wait."],
        "connecting slow": ["The phone does not answer", "Look at its screen: it may ask for your permission."],
        "running": ["Connected", "Waiting for the picture of the phone."],
        "refused": ["Connection refused", "The phone and the radio could not agree. Look at the phone, then try again."],
        "ended": ["Android Auto has ended", "The phone is still connected."],
        "unplugged": ["Phone unplugged", "Connect it again to go on with Android Auto."],
    })
    head = None
    line = None
    hint = None
    button = None                                   # another try with the phone that is there
    label = None

    def __init__(self):
        self.mView = MovieClip()
        super().__init__()
        AndroidAuto.draw(self.mView, 320, 125, 90)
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
        AndroidAuto.shared.addEventListener(AndroidAuto.CHANGE, self.onNews, False, 0, True)
        self.button.addEventListener(MouseEvent.CLICK, self.onAgain, False, 0, True)

    @protected
    @override
    def removeListeners(self) -> void:
        super().removeListeners()
        AndroidAuto.shared.removeEventListener(AndroidAuto.CHANGE, self.onNews)
        self.button.removeEventListener(MouseEvent.CLICK, self.onAgain)

    @protected
    @override
    def initScreen(self) -> void:
        super().initScreen()
        self.onNews()

    def onNews(self, e=None):
        state = AndroidAuto.shared.state
        texts = AndroidAutoScreen.TEXTS[state + " slow"] if AndroidAuto.shared.slow else None
        texts = texts or AndroidAutoScreen.TEXTS[state]
        self.head.text = AndroidAuto.NAME
        self.line.text = texts[0]
        self.hint.text = texts[1]
        self.button.visible = state == "ended" or state == "refused"
        self.label.text = "Start again" if self.button.visible else " "

    def onAgain(self, e):
        AndroidAuto.again()

    @protected
    @override
    def back(self, e: Event = None) -> void:
        AndroidAuto.shared.leave()
