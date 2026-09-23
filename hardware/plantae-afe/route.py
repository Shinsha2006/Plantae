"""Route the Plantae AFE board.

Two layers, A* maze router on a 0.25 mm grid, with rip-up and retry: when a
connection cannot get through, the connections blocking it are torn out, it is
routed, and they go back on the queue. GND sits on a bottom-side pour over the
electronics and MID on a pour under the terminals, so neither is routed as
tracks.

  "D:/Main/KiCad/10.0/bin/python.exe" route.py
"""
import heapq
import os
import random
import pcbnew

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "plantae-afe.kicad_pcb")

GRID = 0.25
TRACK_W = 0.25
CLEAR = 0.15
VIA_DRILL = 0.3
VIA_PAD = 0.6
MARGIN = 1.5

W = int(130.0 / GRID)
H = int(110.0 / GRID)
LAYERS = (pcbnew.F_Cu, pcbnew.B_Cu)

VIA_COST = 6
BEND_COST = 2
VIA_KEEP = 3
TRACE_KEEP = 1

POUR_NET = "GND"
MID_NET = "MID"
MID_BAND_Y = 88.0

MAX_RIPUPS = 2000        # global budget, so a pathological case still ends
MAX_ATTEMPTS = 40        # per connection


def mm(v):
    return pcbnew.FromMM(v)


def to_cell(x, y):
    return int(round(x / GRID)), int(round(y / GRID))


def cell_mm(cx, cy):
    return cx * GRID, cy * GRID


class Grid:
    """Static pad obstacles plus removable trace cells tagged by connection."""

    def __init__(self):
        self.pad = [dict(), dict()]      # cell -> set of netcodes
        # cell -> {conn_id: netcode}. A cell can be claimed by several
        # connections at once; ripping one must not unblock the others.
        self.trace = [dict(), dict()]

    def stamp_rect(self, li, x0, y0, x1, y1, netcode, grow=0.0):
        a, b = to_cell(x0 - grow, y0 - grow)
        c, d = to_cell(x1 + grow, y1 + grow)
        for cy in range(b, d + 1):
            for cx in range(a, c + 1):
                if 0 <= cx < W and 0 <= cy < H:
                    self.pad[li].setdefault((cx, cy), set()).add(netcode)

    def free_for(self, li, cx, cy, netcode, ignore_traces=False):
        if not (0 <= cx < W and 0 <= cy < H):
            return False
        owners = self.pad[li].get((cx, cy))
        if owners is not None and owners != {netcode}:
            return False
        if not ignore_traces:
            t = self.trace[li].get((cx, cy))
            if t and any(n != netcode for n in t.values()):
                return False
        return True

    def blocker_at(self, li, cx, cy, netcode):
        t = self.trace[li].get((cx, cy))
        if not t:
            return None
        for cid, nc in t.items():
            if nc != netcode:
                return cid
        return None

    def via_fits(self, cx, cy, netcode):
        for li in range(2):
            for dy in range(-VIA_KEEP, VIA_KEEP + 1):
                for dx in range(-VIA_KEEP, VIA_KEEP + 1):
                    if not self.free_for(li, cx + dx, cy + dy, netcode):
                        return False
        return True

    def claim(self, li, cell, conn_id, netcode, keep):
        cx, cy = cell
        for dy in range(-keep, keep + 1):
            for dx in range(-keep, keep + 1):
                c = (cx + dx, cy + dy)
                if 0 <= c[0] < W and 0 <= c[1] < H:
                    self.trace[li].setdefault(c, {})[conn_id] = netcode

    def release(self, conn_id):
        for li in range(2):
            empties = []
            for c, owners in self.trace[li].items():
                if conn_id in owners:
                    del owners[conn_id]
                    if not owners:
                        empties.append(c)
            for c in empties:
                del self.trace[li][c]


def build_obstacles(board):
    grid = Grid()
    keepout = CLEAR + TRACK_W / 2.0
    for li in range(2):
        grid.stamp_rect(li, 0, 0, 130.0, MARGIN, -1)
        grid.stamp_rect(li, 0, 110.0 - MARGIN, 130.0, 110.0, -1)
        grid.stamp_rect(li, 0, 0, MARGIN, 110.0, -1)
        grid.stamp_rect(li, 130.0 - MARGIN, 0, 130.0, 110.0, -1)

    pads = []
    for fp in board.GetFootprints():
        for pad in fp.Pads():
            bb = pad.GetBoundingBox()
            nc = pad.GetNetCode()
            pos = pad.GetPosition()
            pads.append((nc, pcbnew.ToMM(pos.x), pcbnew.ToMM(pos.y),
                         fp.GetReference(), pad.GetNumber()))
            for li in range(2):
                grid.stamp_rect(li, pcbnew.ToMM(bb.GetLeft()), pcbnew.ToMM(bb.GetTop()),
                                pcbnew.ToMM(bb.GetRight()), pcbnew.ToMM(bb.GetBottom()),
                                nc, keepout)
    return grid, pads


def astar(grid, starts, goals, netcode, ignore_traces=False):
    goalset = set(goals)
    openq = []
    came = {}
    gscore = {}

    def h(n):
        _, x, y = n
        return min(abs(x - gx) + abs(y - gy) for _, gx, gy in goals)

    for s in starts:
        gscore[s] = 0
        heapq.heappush(openq, (h(s), 0, s, None))

    while openq:
        _, g, cur, prev = heapq.heappop(openq)
        if cur in came and gscore.get(cur, 1 << 30) < g:
            continue
        came.setdefault(cur, prev)
        if cur in goalset:
            path = [cur]
            while came[path[-1]] is not None:
                path.append(came[path[-1]])
            return path[::-1]
        li, x, y = cur
        for n in ((li, x + 1, y), (li, x - 1, y), (li, x, y + 1), (li, x, y - 1),
                  (1 - li, x, y)):
            nl, nx, ny = n
            if not grid.free_for(nl, nx, ny, netcode, ignore_traces):
                continue
            if nl != li and not ignore_traces and not grid.via_fits(nx, ny, netcode):
                continue
            step = VIA_COST if nl != li else 1
            if prev is not None and nl == li:
                if (prev[1] - x, prev[2] - y) != (x - nx, y - ny):
                    step += BEND_COST
            ng = g + step
            if ng < gscore.get(n, 1 << 30):
                gscore[n] = ng
                heapq.heappush(openq, (ng + h(n), ng, n, cur))
    return None


class Conn:
    __slots__ = ("cid", "net", "name", "a", "b", "items", "tries")

    def __init__(self, cid, net, name, a, b):
        self.cid, self.net, self.name = cid, net, name
        self.a, self.b = a, b
        self.items = []
        self.tries = 0


def emit(board, grid, conn, path):
    runs = []
    cur = [path[0]]
    for node in path[1:]:
        if node[0] != cur[-1][0]:
            runs.append(cur)
            cur = [node]
        else:
            cur.append(node)
    runs.append(cur)

    for run in runs:
        li = run[0][0]
        pts = [run[0]]
        for n in run[1:]:
            if len(pts) >= 2:
                a, b = pts[-2], pts[-1]
                if (b[1] - a[1], b[2] - a[2]) == (n[1] - b[1], n[2] - b[2]):
                    pts[-1] = n
                    continue
            pts.append(n)
        for a, b in zip(pts, pts[1:]):
            t = pcbnew.PCB_TRACK(board)
            x0, y0 = cell_mm(a[1], a[2])
            x1, y1 = cell_mm(b[1], b[2])
            t.SetStart(pcbnew.VECTOR2I(mm(x0), mm(y0)))
            t.SetEnd(pcbnew.VECTOR2I(mm(x1), mm(y1)))
            t.SetWidth(mm(TRACK_W))
            t.SetLayer(LAYERS[li])
            t.SetNetCode(conn.net)
            board.Add(t)
            conn.items.append(t)
        for node in run:
            grid.claim(li, (node[1], node[2]), conn.cid, conn.net, TRACE_KEEP)

    for a, b in zip(path, path[1:]):
        if a[0] != b[0]:
            v = pcbnew.PCB_VIA(board)
            x, y = cell_mm(a[1], a[2])
            v.SetPosition(pcbnew.VECTOR2I(mm(x), mm(y)))
            v.SetDrill(mm(VIA_DRILL))
            v.SetWidth(mm(VIA_PAD))
            v.SetNetCode(conn.net)
            board.Add(v)
            conn.items.append(v)
            for li in range(2):
                grid.claim(li, (a[1], a[2]), conn.cid, conn.net, VIA_KEEP)


def rip(board, grid, conn):
    for item in conn.items:
        board.Remove(item)
    conn.items = []
    grid.release(conn.cid)


def find_blockers(grid, conn):
    """Path ignoring other nets' traces, then report whose traces it crossed."""
    sa, sb = to_cell(*conn.a[:2]), to_cell(*conn.b[:2])
    path = astar(grid, [(0, sa[0], sa[1]), (1, sa[0], sa[1])],
                 [(0, sb[0], sb[1]), (1, sb[0], sb[1])], conn.net,
                 ignore_traces=True)
    if not path:
        return []
    ids = []
    for li, x, y in path:
        b = grid.blocker_at(li, x, y, conn.net)
        if b is not None and b not in ids:
            ids.append(b)
    return ids


def build_connections(board, pads, names):
    """One chain per net, nearest neighbour first."""
    bynet = {}
    for nc, x, y, ref, num in pads:
        if nc:
            bynet.setdefault(nc, []).append((x, y, ref, num))

    conns = []
    cid = 0
    for nc, plist in bynet.items():
        name = names.get(nc, "?")
        if name == POUR_NET or len(plist) < 2:
            continue
        if name == MID_NET:
            # Pads sitting on the MID pour are already joined by copper.
            done = [p for p in plist if p[1] > MID_BAND_Y]
            todo = [p for p in plist if p[1] <= MID_BAND_Y]
            if not done:
                done, todo = plist[:1], plist[1:]
        else:
            done, todo = plist[:1], plist[1:]
        while todo:
            i, _ = min(((i, min(abs(p[0] - c[0]) + abs(p[1] - c[1]) for c in done))
                        for i, p in enumerate(todo)), key=lambda t: t[1])
            p = todo.pop(i)
            anchor = min(done, key=lambda c: abs(p[0] - c[0]) + abs(p[1] - c[1]))
            conns.append(Conn(cid, nc, name, anchor, p))
            cid += 1
            done.append(p)
    return conns


def attempt(seed):
    random.seed(seed)
    board = pcbnew.LoadBoard(SRC)
    grid, pads = build_obstacles(board)
    names = {n.GetNetCode(): n.GetNetname()
             for n in board.GetNetInfo().NetsByNetcode().values()}
    conns = build_connections(board, pads, names)

    BUSES = ("+5V", "+3V3", "5VIN", "SDA", "SCL", "SIG", "AOUT", "G18", "G7",
             "EN", "S0", "S1", "S2", "S3", "DRV", "DIV", "ND", "A2RAIL", "A3NTC")

    def rank(c):
        # A little jitter per seed: rip-up gets most of the way there, and a
        # different starting order settles the last stubborn net.
        j = random.random() * 3 if seed else 0.0
        if c.name in BUSES:
            return (0, c.cid + j)
        if c.name.startswith("PA"):
            return (1, int(c.name[2:]) + j)
        return (2, c.cid + j)

    queue = sorted(conns, key=rank)
    byid = {c.cid: c for c in conns}
    ripups = 0
    failed = []

    while queue:
        conn = queue.pop(0)
        sa, sb = to_cell(*conn.a[:2]), to_cell(*conn.b[:2])
        path = astar(grid, [(0, sa[0], sa[1]), (1, sa[0], sa[1])],
                     [(0, sb[0], sb[1]), (1, sb[0], sb[1])], conn.net)
        if path:
            emit(board, grid, conn, path)
            continue
        conn.tries += 1
        if conn.tries > MAX_ATTEMPTS or ripups >= MAX_RIPUPS:
            failed.append(conn)
            continue
        blockers = find_blockers(grid, conn)
        if not blockers:
            failed.append(conn)
            continue
        for bid in blockers[:8]:
            victim = byid[bid]
            if victim.items:
                rip(board, grid, victim)
                queue.append(victim)
                ripups += 1
        queue.insert(0, conn)

    return board, conns, failed, ripups, grid, names, pads


def main():
    best = None
    for seed in range(0, 10):
        board, conns, failed, ripups, grid, names, pads = attempt(seed)
        print("seed %d: routed %d/%d, ripups %d"
              % (seed, len(conns) - len(failed), len(conns), ripups))
        if best is None or len(failed) < len(best[2]):
            best = (board, conns, failed, grid, names, pads)
        if not failed:
            break
    board, conns, failed, grid, names, pads = best
    add_pours(board)
    stitch_pours(board, pads)
    board.Save(os.path.join(HERE, "plantae-afe.kicad_pcb"))
    print("FINAL routed %d/%d" % (len(conns) - len(failed), len(conns)))
    for c in failed:
        print("  FAILED %-7s %s.%s -> %s.%s" % (c.name, c.a[2], c.a[3], c.b[2], c.b[3]))


def stitch_pours(board, pads):
    """Vias tying each pour's two sides together.

    Run after filling, so a via only goes where copper actually exists on both
    layers: earlier attempts placed vias into areas the fill later discarded,
    leaving them stranded.
    """
    holes = [(px, py) for _, px, py, _, _ in pads]
    for t in board.Tracks():
        if isinstance(t, pcbnew.PCB_VIA):
            holes.append((pcbnew.ToMM(t.GetPosition().x), pcbnew.ToMM(t.GetPosition().y)))

    # The via pad needs copper all around it, not just at its centre: the fill
    # hugs neighbouring traces, so a centre-only test drops vias right against
    # them. Sample a ring at the pad radius plus clearance.
    RING = VIA_PAD / 2.0 + CLEAR
    OFFSETS = [(0.0, 0.0)] + [(RING * dx, RING * dy) for dx, dy in
                              ((1, 0), (-1, 0), (0, 1), (0, -1),
                               (0.7, 0.7), (-0.7, 0.7), (0.7, -0.7), (-0.7, -0.7))]

    def filled(zone, x, y):
        layer = zone.GetLayer()
        if not zone.HasFilledPolysForLayer(layer):
            return False
        polys = zone.GetFilledPolysList(layer)
        return all(polys.Contains(pcbnew.VECTOR2I(mm(x + ox), mm(y + oy)))
                   for ox, oy in OFFSETS)

    zones = list(board.Zones())
    placed = 0
    for netname in (POUR_NET, MID_NET):
        net = board.FindNet(netname)
        if net is None:
            continue
        top = [z for z in zones if z.GetNetname() == netname and z.GetLayer() == pcbnew.F_Cu]
        bot = [z for z in zones if z.GetNetname() == netname and z.GetLayer() == pcbnew.B_Cu]
        y = 3.0
        while y < 108.0:
            x = 3.0
            while x < 127.0:
                if (any(filled(z, x, y) for z in top)
                        and any(filled(z, x, y) for z in bot)
                        and all((px - x) ** 2 + (py - y) ** 2 >= 4.0 for px, py in holes)):
                    v = pcbnew.PCB_VIA(board)
                    v.SetPosition(pcbnew.VECTOR2I(mm(x), mm(y)))
                    v.SetDrill(mm(VIA_DRILL))
                    v.SetWidth(mm(VIA_PAD))
                    v.SetNetCode(net.GetNetCode())
                    board.Add(v)
                    holes.append((x, y))
                    placed += 1
                x += 5.0
            y += 5.0
    pcbnew.ZONE_FILLER(board).Fill(board.Zones())
    print("stitching vias: %d" % placed)
    return placed


def add_pours(board):
    # Ground also goes on the top layer, filling whatever the traces leave
    # free. It bridges bottom-side fragments through their shared pads and
    # gives the analog front end a reference plane on both sides.
    for netname, rect, layer in ((POUR_NET, (0.5, 0.5, 129.5, MID_BAND_Y - 1.5), pcbnew.B_Cu),
                                 (MID_NET, (0.5, MID_BAND_Y + 0.5, 129.5, 109.5), pcbnew.B_Cu),
                                 (POUR_NET, (0.5, 0.5, 129.5, MID_BAND_Y - 1.5), pcbnew.F_Cu),
                                 (MID_NET, (0.5, MID_BAND_Y + 0.5, 129.5, 109.5), pcbnew.F_Cu)):
        net = board.FindNet(netname)
        if net is None:
            continue
        x0, y0, x1, y1 = rect
        zone = pcbnew.ZONE(board)
        zone.SetLayer(layer)
        zone.SetNet(net)
        zone.SetLocalClearance(mm(0.2))
        zone.SetMinThickness(mm(0.13))
        # Solid connections, not thermal spokes: the spokes cannot fit between
        # the DevKit's pin rows, which left ground pads stranded. Hand
        # soldering a pad on a solid pour just wants a hotter iron.
        zone.SetPadConnection(pcbnew.ZONE_CONNECTION_FULL)
        # Traces cut the pour into islands; drop any that end up orphaned
        # rather than leaving floating copper on the board.
        zone.SetIslandRemovalMode(pcbnew.ISLAND_REMOVAL_MODE_ALWAYS)
        pts = pcbnew.VECTOR_VECTOR2I()
        for x, y in [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]:
            pts.append(pcbnew.VECTOR2I(mm(x), mm(y)))
        zone.AddPolygon(pts)
        board.Add(zone)
    pcbnew.ZONE_FILLER(board).Fill(board.Zones())


if __name__ == "__main__":
    main()
