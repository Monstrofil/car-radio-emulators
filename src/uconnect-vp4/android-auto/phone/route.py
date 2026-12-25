# SPDX-License-Identifier: GPL-2.0-or-later
"""A town that does not exist, the way through it, and what to say on the way. Right-hand traffic.

Metres; x to the east, y to the south. A direction is in degrees, 0 to the north, clockwise."""
import heapq
import math

COLUMNS = {0: "Quill Street", 310: "Maple Row", 660: "Kiln Lane", 1040: "Harbour Street", 1420: "East Parade"}
ROWS = {0: "North Road", 290: "Chapel Street", 610: "Main Street", 930: "Canal Walk", 1260: "South Road"}
RING, RING_AT = 26, (660, 610)
CLOSED = {((310, 0), (310, 290)), ((1040, 610), (1040, 930)), ((0, 930), (310, 930)), ((1040, 1260), (1420, 1260)),
          ((660, 930), (660, 1260))}
LAKE = [(1110, 690), (1220, 660), (1340, 700), (1370, 790), (1300, 870), (1180, 880), (1100, 800)]
PARK = (30, 640, 250, 260)
# name, address, crossing, and how far beyond it on the street to that neighbour
PLACES = [("Test Square", "1 Test Square", (1420, 290), (1420, 610), 120), ("Mill Station", "20 Canal Walk", (1040, 930), (1420, 930), 150),
          ("Corner Bakery", "7 Kiln Lane", (660, 610), (660, 290), 180), ("Lakeside Park", "Main Street", (1040, 610), (1420, 610), 190),
          ("Workshop", "3 South Road", (310, 1260), (660, 1260), 160), ("North Gate", "88 North Road", (660, 0), (1040, 0), 170)]
START = ((0, 1260), (0, 930))


def streets():
    """{crossing: {neighbour: name}}"""
    out = {(x, y): {} for x in COLUMNS for y in ROWS}

    def join(a, b, name):
        if (a, b) not in CLOSED and (b, a) not in CLOSED:
            out[a][b] = out[b][a] = name
    xs, ys = list(COLUMNS), list(ROWS)
    for x in xs:
        for a, b in zip(ys, ys[1:]):
            join((x, a), (x, b), COLUMNS[x])
    for y in ys:
        for a, b in zip(xs, xs[1:]):
            join((a, y), (b, y), ROWS[y])
    join((1040, 290), (1420, 0), "Old Tram Way")
    join((310, 930), (0, 1260), "Old Tram Way")
    return out


STREETS = streets()


def direction(a, b):
    return math.degrees(math.atan2(b[0] - a[0], a[1] - b[1])) % 360


def turn_of(before, after):
    """Degrees to the right, negative to the left"""
    return (after - before + 180) % 360 - 180


def between(a, b, way):
    d = math.dist(a, b) or 1
    return a[0] + (b[0] - a[0]) * way / d, a[1] + (b[1] - a[1]) * way / d


def shortest(start, end, coming=None):
    """Crossings from start to end. A turn costs as much as 60 m, turning back from @coming is not allowed"""
    todo, seen = [(0, [start])], set()
    while todo:
        cost, path = heapq.heappop(todo)
        here, last = path[-1], path[-2] if len(path) > 1 else coming
        if here == end:
            return path
        if (here, last) in seen:
            continue
        seen.add((here, last))
        for there in STREETS[here]:
            if there != last:
                bend = last and abs(turn_of(direction(last, here), direction(here, there))) > 20
                heapq.heappush(todo, (cost + math.dist(here, there) + 60 * bool(bend), path + [there]))
    raise ValueError("no way")


class Step:
    """@at: metres from the start of the route; @road: the street to turn into; @exit: of a roundabout, else 0"""
    def __init__(self, at, angle, road, exit=0, end=False):
        self.at, self.angle, self.road, self.exit, self.end = at, angle, road, exit, end

    @property
    def side(self):
        return 3 if self.end or abs(self.angle) < 20 else 2 if self.angle > 0 else 1

    @property
    def event(self):
        """The old form's number"""
        a = abs(self.angle)
        return 19 if self.end else 13 if self.exit else 14 if a < 20 else 3 if a < 55 else 4 if a < 120 else 5 if a < 165 else 6

    @property
    def kind(self):
        """The new form's number"""
        if self.end or self.exit:
            return 42 if self.end else 35
        return {14: 36, 3: 6, 4: 8, 5: 10, 6: 12}[self.event] - (self.angle < 0 and self.event != 14)

    @property
    def travelled(self):
        """The angle of a roundabout from the way in to the way out"""
        return round(180 - self.angle)

    @property
    def words(self):
        if self.end:
            return "you have arrived"
        if self.exit:
            return "at the roundabout take the %s exit" % ("first", "second", "third", "fourth")[min(self.exit, 4) - 1]
        side = "right" if self.angle > 0 else "left"
        return {14: "go straight", 3: "keep " + side, 4: "turn " + side, 5: "turn sharp " + side, 6: "make a u turn"}[self.event]


class Route:
    def __init__(self, place, start=START, offset=0):
        """@start: the crossing behind the car and the one before it, @offset: metres beyond the first"""
        self.name, self.address, last, beyond, extra = place
        path = shortest(start[1], last, start[0])
        if len(path) > 1 and path[-2] == beyond:        # it would turn round at the end
            path = path[:-1] + [last]
        nodes = [between(*start, offset)] + path + [between(last, beyond, extra)]
        names = [STREETS[start[0]][start[1]]] + [STREETS[a][b] for a, b in zip(path, path[1:])] + [STREETS[last][beyond]]
        self.first_road, self.names = names[0], names
        self.points, self.length, self.steps, self.lengths = [nodes[0]], 0, [], [0]
        self.roads = [(0, names[0], start)]
        links = [start] + list(zip(path, path[1:])) + [(last, beyond)]
        for i in range(1, len(nodes) - 1):
            a, b, c = nodes[i - 1:i + 2]
            angle, exit = turn_of(direction(a, b), direction(b, c)), 0
            if b == RING_AT:
                exit = self.round(a, b, c, angle)
                at = self.length
            else:
                near = min(16, math.dist(a, b) / 3, math.dist(b, c) / 3)
                p, q = between(b, a, near), between(b, c, near)
                self.to(p)
                at = self.length
                for t in range(1, 7):
                    t /= 6
                    self.to(tuple((1 - t) ** 2 * p[k] + 2 * t * (1 - t) * b[k] + t * t * q[k] for k in (0, 1)))
            if exit or abs(angle) >= 20 or names[i] != names[i - 1]:
                self.steps.append(Step(at, angle, names[i], exit))
            self.roads.append((self.length, names[i], links[i]))
        self.to(nodes[-1])
        self.steps.append(Step(self.length, 0, self.name, end=True))

    def to(self, point):
        self.length += math.dist(self.points[-1], point)
        self.points.append(point)
        self.lengths.append(self.length)

    def round(self, a, b, c, angle):
        """Against the clock round the ring. The number of the exit"""
        come, go = direction(b, a), direction(b, c)
        self.to(between(b, a, RING + 14))
        way = (come - go) % 360 or 360
        for i in range(1, 13):
            d = math.radians(come - 12 - (way - 24) * i / 12)
            self.to((b[0] + math.sin(d) * RING, b[1] - math.cos(d) * RING))
        self.to(between(b, c, RING + 14))
        return sum(0 < (come - direction(b, n)) % 360 <= way for n in STREETS[b])

    def at(self, metres):
        """x, y, direction"""
        low, high = 0, len(self.points) - 1
        while high - low > 1:
            mid = (low + high) // 2
            low, high = (mid, high) if self.lengths[mid] <= metres else (low, mid)
        a, b = self.points[low], self.points[high]
        return (*between(a, b, metres - self.lengths[low]), direction(a, b))

    def road(self, metres):
        return next(r for r in reversed(self.roads) if r[0] <= metres)


def shown(metres):
    """What a driver reads: the number times 1000, its unit as in DistanceUnits, the text"""
    if metres >= 950:
        tenths = round(metres / 100)
        return tenths * 100, 3, "%d.%d km" % divmod(tenths, 10)
    step = 50 if metres > 300 else 10
    metres = max(0, round(metres / step) * step)
    return metres * 1000, 1, "%d m" % metres


class Guide:
    """The drive along a route. tick() gives what is new: "turn", "say TEXT", "arrived", "rerouting", "route" """
    def __init__(self, place, start=START, offset=5, speed=14):
        self.route, self.done, self.speed, self.lost, self.told = Route(place, start, offset), 0, speed, 0, set()
        self.place, self.heading = place, self.route.at(0)[2]
        self.fresh = True

    @property
    def step(self):
        return next((s for s in self.route.steps if s.at > self.done), self.route.steps[-1])

    @property
    def distance(self):
        return max(0, self.step.at - self.done)

    @property
    def left(self):
        return max(0, self.route.length - self.done)

    @property
    def road(self):
        return self.route.road(self.done)[1]

    @property
    def here(self):
        """The street between two crossings, and how far on it: from here a new route can start"""
        link = self.route.road(self.done)[2]
        return link, max(0, min(math.dist(link[0], self.route.at(self.done)[:2]), math.dist(*link) - 60))

    def skip(self):
        """To shortly before the next turn, or past it if that is near"""
        if self.distance < 45:
            self.done = min(self.route.length, self.step.at + 1)
        if not self.step.end or self.distance > 45:
            self.done = max(self.done, self.step.at - 40)

    def leave(self):
        self.lost = 3.0

    def tick(self, seconds):
        news, before = [], self.step
        if self.lost > 0:
            self.lost -= seconds
            if self.lost > 0:
                return ["rerouting"]
            self.route, self.done, self.told, self.fresh = Route(self.place, *self.here), 0, set(), False
            news += ["route", "say new route"]
        elif self.fresh:
            self.fresh = False
            news += ["route"]
        self.done = min(self.route.length, self.done + self.speed * seconds)
        step, distance = self.step, self.distance
        if step is not before or "route" in news:
            news.append("turn")
        for near, words in ((300, "in 300 metres "), (55, "")):
            if distance <= near and (step.at, near) not in self.told:
                self.told.add((step.at, near))
                if near == 55 or distance > 200:
                    self.told.add((step.at, 300))
                    if not step.end:
                        news.append("say " + words + step.words)
        if self.done >= self.route.length:
            news += ["say you have arrived", "arrived"]
        x = turn_of(self.heading, self.route.at(self.done)[2])
        self.heading = (self.heading + max(-90 * seconds, min(90 * seconds, x * min(1, 6 * seconds)))) % 360
        return news
