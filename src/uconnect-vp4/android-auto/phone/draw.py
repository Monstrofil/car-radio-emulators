# SPDX-License-Identifier: GPL-2.0-or-later
"""Drawing with the cairo library, called directly: no Python package for it is needed. All shapes here are our own."""
import ctypes
import math
from ctypes import c_char_p, c_double as D, c_int as I, c_void_p as P

MISSING = "the screens are drawn with cairo: install the package libcairo2 (Ubuntu), and fonts-dejavu-core for the letters"


class Extents(ctypes.Structure):
    _fields_ = [(n, D) for n in ("x", "y", "width", "height", "advance", "advance_y")]


class FontExtents(ctypes.Structure):
    _fields_ = [(n, D) for n in ("ascent", "descent", "height", "advance", "advance_y")]


def load():
    try:
        lib = ctypes.CDLL("libcairo.so.2")
    except OSError:
        raise RuntimeError(MISSING) from None
    for name, result, *kinds in (
            ("image_surface_create", P, I, I, I), ("image_surface_get_data", P, P), ("image_surface_get_stride", I, P),
            ("surface_flush", None, P), ("surface_write_to_png", I, P, c_char_p), ("create", P, P), ("status", I, P),
            ("save", None, P), ("restore", None, P), ("scale", None, P, D, D), ("translate", None, P, D, D), ("rotate", None, P, D),
            ("identity_matrix", None, P), ("reset_clip", None, P), ("clip", None, P), ("paint", None, P), ("new_path", None, P),
            ("set_source_rgba", None, P, D, D, D, D), ("rectangle", None, P, D, D, D, D), ("fill", None, P),
            ("fill_preserve", None, P), ("stroke", None, P), ("set_line_width", None, P, D), ("set_line_cap", None, P, I),
            ("set_line_join", None, P, I), ("move_to", None, P, D, D), ("line_to", None, P, D, D), ("close_path", None, P),
            ("arc", None, P, D, D, D, D, D), ("arc_negative", None, P, D, D, D, D, D), ("new_sub_path", None, P),
            ("select_font_face", None, P, c_char_p, I, I), ("set_font_size", None, P, D), ("show_text", None, P, c_char_p),
            ("text_extents", None, P, c_char_p, ctypes.POINTER(Extents)),
            ("font_extents", None, P, ctypes.POINTER(FontExtents))):
        f = getattr(lib, "cairo_" + name)
        f.restype, f.argtypes = result, kinds
    return lib


def rgb(colour, alpha=1.0):
    return (int(colour[1:3], 16) / 255, int(colour[3:5], 16) / 255, int(colour[5:7], 16) / 255, alpha)


class Canvas:
    FONT = b"DejaVu Sans"

    def __init__(self, width, height):
        self.lib, self.width, self.height = load(), width, height
        self.surface = self.lib.cairo_image_surface_create(1, width, height)          # 32 bits: blue, green, red, none
        self.c = self.lib.cairo_create(self.surface)
        if self.lib.cairo_status(self.c):
            raise RuntimeError("cairo gives no picture of %dx%d" % (width, height))
        self.stride = self.lib.cairo_image_surface_get_stride(self.surface)
        assert self.stride == 4 * width
        self.lib.cairo_set_line_cap(self.c, 1)
        self.lib.cairo_set_line_join(self.c, 1)

    def __getattr__(self, name):                    # save, restore, scale, translate, rotate, clip, move_to ...
        f, c = getattr(self.lib, "cairo_" + name), self.c
        call = lambda *args: f(c, *args)            # noqa: E731
        setattr(self, name, call)
        return call

    def pixels(self):
        self.lib.cairo_surface_flush(self.surface)
        return ctypes.string_at(self.lib.cairo_image_surface_get_data(self.surface), self.stride * self.height)

    def png(self, path):
        if self.lib.cairo_surface_write_to_png(self.surface, path.encode()):
            raise OSError("cannot write " + path)

    def colour(self, colour, alpha=1.0):
        self.set_source_rgba(*rgb(colour, alpha))

    def clear(self, colour):
        self.colour(colour)
        self.paint()

    def rect(self, x, y, w, h, colour, alpha=1.0):
        self.colour(colour, alpha)
        self.rectangle(x, y, w, h)
        self.fill()

    def round_path(self, x, y, w, h, r):
        r = min(r, w / 2, h / 2)
        self.new_sub_path()
        for cx, cy, a in ((x + w - r, y + r, -90), (x + w - r, y + h - r, 0), (x + r, y + h - r, 90), (x + r, y + r, 180)):
            self.arc(cx, cy, r, math.radians(a), math.radians(a + 90))
        self.close_path()

    def round(self, x, y, w, h, colour, r=14, alpha=1.0, edge=None, edge_width=3):
        self.colour(colour, alpha)
        self.round_path(x, y, w, h, r)
        self.fill()
        if edge:
            self.colour(edge)
            self.set_line_width(edge_width)
            self.round_path(x, y, w, h, r)
            self.stroke()

    def circle(self, x, y, r, colour, alpha=1.0):
        self.colour(colour, alpha)
        self.new_sub_path()
        self.arc(x, y, r, 0, 2 * math.pi)
        self.fill()

    def line(self, points, colour, width, alpha=1.0, closed=False):
        self.colour(colour, alpha)
        self.set_line_width(width)
        self.path(points, closed)
        self.stroke()

    def shape(self, points, colour, alpha=1.0):
        self.colour(colour, alpha)
        self.path(points, True)
        self.fill()

    def path(self, points, closed=False):
        self.new_path()
        for i, (x, y) in enumerate(points):
            (self.line_to if i else self.move_to)(x, y)
        if closed:
            self.close_path()

    def font(self, size, bold):
        self.select_font_face(self.FONT, 0, int(bold))
        self.set_font_size(size)

    @staticmethod
    def encoded(text):
        return text.replace("\0", " ").encode(errors="replace")

    def text_width(self, text, size, bold=False):
        e = Extents()
        self.font(size, bold)
        self.text_extents(self.encoded(text), ctypes.byref(e))
        return e.advance

    def fit(self, text, size, bold, width):
        """The text, shortened to this width"""
        text = text[:200]
        if self.text_width(text, size, bold) <= width:
            return text
        while text and self.text_width(text + "…", size, bold) > width:
            text = text[:-1]
        return text.rstrip() + "…"

    def text(self, x, y, text, size, colour, bold=False, align=0, width=None):
        """@y is the middle of the line; @align: 0 from x on, 0.5 around x, 1 up to x"""
        if width:
            text = self.fit(text, size, bold, width)
        f = FontExtents()
        shown = self.text_width(text, size, bold)
        self.font_extents(ctypes.byref(f))
        self.colour(colour)
        self.move_to(x - shown * align, y + (f.ascent - f.descent) / 2)
        self.show_text(self.encoded(text))
        self.new_path()
        return shown

    # ---- signs; @s is the size, x and y the middle ----

    def icon(self, name, x, y, s, colour):
        self.save()
        self.translate(x, y)
        self.scale(s / 100, s / 100)
        getattr(self, "icon_" + name)(colour)
        self.restore()

    def icon_home(self, c):
        self.shape([(-46, -2), (0, -44), (46, -2)], c)
        self.rect(-32, -4, 64, 46, c)

    def icon_music(self, c):
        self.circle(-22, 30, 15, c)
        self.circle(26, 20, 15, c)
        self.line([(-11, 28), (-11, -36), (37, -44), (37, 18)], c, 9)
        self.line([(-11, -22), (37, -30)], c, 9)

    def icon_map(self, c):
        self.shape([(-46, -30), (-16, -42), (16, -30), (46, -42), (46, 30), (16, 42), (-16, 30), (-46, 42)], c, .35)
        self.line([(-30, 24), (-10, 2), (10, 12), (30, -20)], c, 9)
        self.circle(30, -20, 11, c)

    def icon_phone(self, c):
        """A telephone upright, with waves"""
        self.line([(-34, -34), (10, -34), (10, 38), (-34, 38)], c, 10, closed=True)
        self.line([(-18, 22), (-6, 22)], c, 8)
        self.colour(c)
        self.set_line_width(8)
        for r in (14, 32):
            self.new_path()
            self.arc(16, -6, r, -.9, .9)
            self.stroke()

    def icon_answer(self, c):
        self.line([(-34, 4), (-10, 28), (36, -24)], c, 14)

    def icon_end(self, c):
        self.line([(-28, -28), (28, 28)], c, 14)
        self.line([(-28, 28), (28, -28)], c, 14)

    def icon_mic(self, c):
        self.round(-15, -46, 30, 58, c, 15)
        self.colour(c)
        self.set_line_width(8)
        self.new_path()
        self.arc(0, -4, 28, 0, math.pi)
        self.stroke()
        self.line([(0, 24), (0, 42)], c, 8)
        self.line([(-18, 43), (18, 43)], c, 8)

    def icon_test(self, c):
        """Three sliders"""
        for y, knob in ((-28, 16), (0, -20), (28, 6)):
            self.line([(-42, y), (42, y)], c, 7)
            self.circle(knob, y, 12, c)

    def icon_car(self, c):
        self.shape([(-46, 18), (-46, -4), (-30, -8), (-18, -30), (18, -30), (32, -8), (46, -4), (46, 18)], c)
        self.circle(-24, 20, 12, c)
        self.circle(24, 20, 12, c)
        self.shape([(-20, -10), (-12, -23), (13, -23), (21, -10)], "#ffffff", .7)

    def icon_play(self, c):
        self.shape([(-26, -38), (40, 0), (-26, 38)], c)

    def icon_pause(self, c):
        self.rect(-30, -36, 20, 72, c)
        self.rect(10, -36, 20, 72, c)

    def icon_next(self, c):
        self.shape([(-36, -34), (16, 0), (-36, 34)], c)
        self.rect(20, -34, 14, 68, c)

    def icon_previous(self, c):
        self.shape([(36, -34), (-16, 0), (36, 34)], c)
        self.rect(-34, -34, 14, 68, c)

    def icon_back(self, c):
        self.line([(18, -34), (-18, 0), (18, 34)], c, 13)

    def icon_down(self, c):
        self.line([(-34, -16), (0, 18), (34, -16)], c, 13)

    def icon_up(self, c):
        self.line([(-34, 16), (0, -18), (34, 16)], c, 13)

    def icon_plus(self, c):
        self.line([(-30, 0), (30, 0)], c, 13)
        self.line([(0, -30), (0, 30)], c, 13)

    def icon_minus(self, c):
        self.line([(-30, 0), (30, 0)], c, 13)

    def icon_list(self, c):
        for y in (-28, 0, 28):
            self.line([(-16, y), (40, y)], c, 10)
            self.circle(-38, y, 7, c)

    def icon_flag(self, c):
        self.line([(-26, -44), (-26, 44)], c, 9)
        self.shape([(-24, -42), (36, -24), (-24, -2)], c)

    def arrow(self, points, c, width=13):
        """A line with a head at its end"""
        (x, y), (px, py) = points[-1], points[-2]
        a, s = math.atan2(y - py, x - px), 26
        self.line(points, c, width)
        self.shape([(x + math.cos(a + d) * r, y + math.sin(a + d) * r) for d, r in ((0, s), (2.2, s), (-2.2, s))], c)

    def turn(self, angle, x, y, s, colour):
        """What to do at the next crossing. @angle: degrees to the right, negative to the left"""
        self.save()
        self.translate(x, y)
        self.scale(s / 100, s / 100)
        if abs(angle) > 165:
            self.arrow([(26, 44), (26, -22), (14, -36), (-12, -36), (-24, -22), (-24, 14)], colour)
        elif abs(angle) < 15:
            self.arrow([(0, 46), (0, -20)], colour)
        else:
            a, side = math.radians(angle), math.copysign(1, angle)
            x0, y0, far = -14 * side * min(1, abs(angle) / 90), 0, 34
            self.arrow([(x0, 46), (x0, y0), (x0 + math.sin(a) * far, y0 - math.cos(a) * far)], colour)
        self.restore()

    def roundabout(self, exit_angle, x, y, s, colour, faint):
        """Right-hand traffic: in from below, round against the clock"""
        self.save()
        self.translate(x, y)
        self.scale(s / 100, s / 100)
        self.colour(faint)
        self.set_line_width(12)
        self.new_path()
        self.arc(0, -4, 24, 0, 2 * math.pi)
        self.stroke()
        out = math.radians(exit_angle - 90)         # on the screen: 0 to the right, clockwise
        self.colour(colour)
        self.set_line_width(13)
        self.new_path()
        self.arc_negative(0, -4, 24, math.pi / 2, out)
        self.stroke()
        self.line([(0, 46), (0, 22)], colour, 13)
        self.arrow([(math.cos(out) * 24, -4 + math.sin(out) * 24), (math.cos(out) * 32, -4 + math.sin(out) * 32)], colour)
        self.restore()


class Layout:
    """Screens are thought up for 640x480 units. This fits them into the part @box of a canvas: places follow its width and its
    height, also if it is flatter, while letters and signs keep their form. @unit: dots for a unit, from the density that the
    radio announces; so letters are as large on a picture that the radio makes smaller. After translate() all is to scale."""

    def __init__(self, canvas, box, unit=None):
        self.c, (self.left, self.top, width, height) = canvas, box
        self.sx, self.sy = width / 640, height / 480
        self.sign = min(self.sx, self.sy)
        unit = max(unit or self.sign, .8 * self.sign)
        self.letter = min(self.sx, unit * (1 + min(1, self.sy / unit)) / 2)     # flatter: a little smaller, not as much as the places
        self.free, self.kept = False, []

    def at(self, x, y):
        return self.left + x * self.sx, self.top + y * self.sy

    def across(self, size):
        """After translate(): what is as long as @size is high before it"""
        return size * self.sy / self.sx

    def save(self):
        self.kept.append(self.free)
        self.c.save()

    def restore(self):
        self.free = self.kept.pop()
        self.c.restore()

    def translate(self, x, y):
        if self.free:
            self.c.translate(x, y)
        else:
            self.c.translate(*self.at(x, y))
            self.c.scale(self.sx, self.sx)
            self.free = True

    def __getattr__(self, name):                    # scale, rotate, clip ...: only after translate(), or without places
        return getattr(self.c, name)

    def rectangle(self, x, y, w, h):
        self.c.rectangle(*(x, y, w, h) if self.free else (*self.at(x, y), w * self.sx, h * self.sy))

    def rect(self, x, y, w, h, colour, alpha=1.0):
        self.colour(colour, alpha)
        self.rectangle(x, y, w, h)
        self.fill()

    def round(self, x, y, w, h, colour, r=14, alpha=1.0, edge=None, edge_width=3):
        if not self.free:
            (x, y), w, h, r, edge_width = self.at(x, y), w * self.sx, h * self.sy, r * self.sign, edge_width * self.sign
        self.c.round(x, y, w, h, colour, r, alpha, edge, edge_width)

    def circle(self, x, y, r, colour, alpha=1.0):
        self.c.circle(*((x, y, r) if self.free else (*self.at(x, y), r * self.sign)), colour, alpha)

    def line(self, points, colour, width, alpha=1.0, closed=False):
        if not self.free:
            points, width = [self.at(*p) for p in points], width * self.sign
        self.c.line(points, colour, width, alpha, closed)

    def shape(self, points, colour, alpha=1.0):
        self.c.shape(points if self.free else [self.at(*p) for p in points], colour, alpha)

    def text_width(self, text, size, bold=False):
        return self.c.text_width(text, size, bold) if self.free else self.c.text_width(text, size * self.letter, bold) / self.sx

    def text(self, x, y, text, size, colour, bold=False, align=0, width=None):
        if not self.free:
            (x, y), size, width = self.at(x, y), size * self.letter, width and width * self.sx
        return self.c.text(x, y, text, size, colour, bold, align, width)

    def icon(self, name, x, y, s, colour):
        self.c.icon(name, *((x, y, s) if self.free else (*self.at(x, y), s * self.sign)), colour)

    def turn(self, angle, x, y, s, colour):
        self.c.turn(angle, *self.at(x, y), s * self.sign, colour)

    def roundabout(self, exit_angle, x, y, s, colour, faint):
        self.c.roundabout(exit_angle, *self.at(x, y), s * self.sign, colour, faint)
