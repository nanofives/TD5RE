#!/usr/bin/env python3
"""[round F FD feature 6] GENERATOR-BUILT set pieces for the auto track.

Mariano asked for set pieces the generator builds itself, next to the ones lifted out of shipped tracks:
a lighthouse, a windmill, a petrol station, a water tower, and the country buildings each area wants (a barn,
a chapel, a cottage). They are authored here as small parametric models out of closed solids (prisms,
tapered cylinders, cones, gable roofs), textured with real Keswick (level001) pages, and handed to
td5_geomlib.py's pool in the same form as a lifted piece: they go through the same page slots, audits and
placement as everything else.

Units: 411 world units per metre (TD5_TG_LANE_WIDTH 1500 over a 3.65 m lane). Local frame as every prefab:
centred on the footprint in X/Z, base at y = 0, y up, local X runs along the road. Every face is a quad or a
triangle; a command per (page, kind) consumes vertices in order, tris before quads (the MODELS.DAT rule).
UVs tile per metre (the sampler wraps). Baked light: a fixed sun, so walls facing it read lighter.

    from tg_built_pieces import built_pieces; pieces = built_pieces()
"""
import math

UPM = 411.0
LV = 1            # every page below is level001's (Keswick)

# level001 pages (by eye on its page sheet)
P_WHITE_WIN = 191   # whitewashed wall, windows
P_WHITE_DOOR = 192  # whitewashed wall, door and window
P_WHITE = 193       # whitewashed wall, one small window
P_STONE_DOOR = 188  # rubble-stone cottage wall, red door
P_STONE_WIN = 190   # rubble-stone wall, windows
P_DRYSTONE = 29     # drystone
P_SANDSTONE = 115   # dressed sandstone blocks
P_SLATE = 31        # slate roof
P_CORRUGATED = 113  # corrugated metal
P_LATTICE = 340     # wooden lattice (windmill sails)
P_SIGN = 168        # red and yellow halves
P_SHOP = 186        # shopfront ("newsagents stores")
P_DARK = 24         # near-black (lantern room)

SUN = (0.45, 0.80, 0.40)


class Mesh:
    def __init__(self):
        self.faces = []                     # (page, [(x,y,z,u,v), ...]) in metres

    def quad(self, page, pts, uvs):
        self.faces.append((page, [p + uv for p, uv in zip(pts, uvs)]))

    def tri(self, page, pts, uvs):
        self.faces.append((page, [p + uv for p, uv in zip(pts, uvs)]))

    # ---------- solids ----------
    def wall(self, page, a, b, y0, y1, tile_w=4.0, tile_h=4.0, u0=0.0):
        """vertical quad from ground segment a-b (x,z) between heights y0..y1"""
        L = math.hypot(b[0] - a[0], b[1] - a[1])
        u1 = u0 + L / tile_w
        self.quad(page, [(a[0], y0, a[1]), (b[0], y0, b[1]), (b[0], y1, b[1]), (a[0], y1, a[1])],
                  [(u0, y0 / tile_h), (u1, y0 / tile_h), (u1, y1 / tile_h), (u0, y1 / tile_h)])

    def box(self, pages, cx, cz, w, d, y0, y1, tile=4.0, top=None):
        """w along x, d along z; pages = (front -z, right +x, back +z, left -x)"""
        x0, x1, z0, z1 = cx - w / 2, cx + w / 2, cz - d / 2, cz + d / 2
        c = [(x0, z0), (x1, z0), (x1, z1), (x0, z1)]
        for i in range(4):
            self.wall(pages[i], c[i], c[(i + 1) % 4], y0, y1, tile, tile)
        if top is not None:
            self.quad(top, [(x0, y1, z0), (x0, y1, z1), (x1, y1, z1), (x1, y1, z0)],
                      [(0, 0), (0, d / tile), (w / tile, d / tile), (w / tile, 0)])

    def gable_roof(self, page, cx, cz, w, d, y0, rise, over=0.5, end_page=None, tile=3.0):
        """ridge along x; end_page closes the two gable triangles"""
        x0, x1 = cx - w / 2 - over, cx + w / 2 + over
        z0, z1 = cz - d / 2 - over, cz + d / 2 + over
        yr = y0 + rise
        slope = math.hypot(d / 2 + over, rise)
        self.quad(page, [(x0, y0, z0), (x1, y0, z0), (x1, yr, cz), (x0, yr, cz)],
                  [(0, 0), ((x1 - x0) / tile, 0), ((x1 - x0) / tile, slope / tile), (0, slope / tile)])
        self.quad(page, [(x1, y0, z1), (x0, y0, z1), (x0, yr, cz), (x1, yr, cz)],
                  [(0, 0), ((x1 - x0) / tile, 0), ((x1 - x0) / tile, slope / tile), (0, slope / tile)])
        ep = end_page if end_page is not None else page
        for x in (cx - w / 2, cx + w / 2):
            self.tri(ep, [(x, y0, cz - d / 2), (x, y0, cz + d / 2), (x, yr - rise * over / (d / 2 + over), cz)],
                     [(0, 0), (d / tile, 0), (d / 2 / tile, rise / tile)])

    def tower(self, page, cx, cz, r0, r1, y0, y1, n=12, tile_w=4.0, tile_h=4.0, uv_rect=None):
        """tapered n-gon prism r0 at y0 to r1 at y1. uv_rect (u0,u1,v0,v1) pins the page area instead of tiling"""
        for i in range(n):
            a0 = 2 * math.pi * i / n
            a1 = 2 * math.pi * (i + 1) / n
            p0 = (cx + r0 * math.cos(a0), y0, cz + r0 * math.sin(a0))
            p1 = (cx + r0 * math.cos(a1), y0, cz + r0 * math.sin(a1))
            p2 = (cx + r1 * math.cos(a1), y1, cz + r1 * math.sin(a1))
            p3 = (cx + r1 * math.cos(a0), y1, cz + r1 * math.sin(a0))
            if uv_rect:
                u0, u1, v0, v1 = uv_rect
                uvs = [(u0, v0), (u1, v0), (u1, v1), (u0, v1)]
            else:
                seg = 2 * math.pi * r0 / n
                uvs = [(i * seg / tile_w, y0 / tile_h), ((i + 1) * seg / tile_w, y0 / tile_h),
                       ((i + 1) * seg / tile_w, y1 / tile_h), (i * seg / tile_w, y1 / tile_h)]
            self.quad(page, [p0, p1, p2, p3], uvs)

    def disc(self, page, cx, cz, r, y, n=12, tile=4.0):
        for i in range(n):
            a0 = 2 * math.pi * i / n
            a1 = 2 * math.pi * (i + 1) / n
            self.tri(page, [(cx, y, cz), (cx + r * math.cos(a1), y, cz + r * math.sin(a1)),
                            (cx + r * math.cos(a0), y, cz + r * math.sin(a0))],
                     [(0.5, 0.5), (0.5 + r * math.cos(a1) / tile, 0.5 + r * math.sin(a1) / tile),
                      (0.5 + r * math.cos(a0) / tile, 0.5 + r * math.sin(a0) / tile)])

    def cone(self, page, cx, cz, r, y0, h, n=12, tile=3.0):
        for i in range(n):
            a0 = 2 * math.pi * i / n
            a1 = 2 * math.pi * (i + 1) / n
            seg = 2 * math.pi * r / n
            sl = math.hypot(r, h)
            self.tri(page, [(cx + r * math.cos(a0), y0, cz + r * math.sin(a0)),
                            (cx + r * math.cos(a1), y0, cz + r * math.sin(a1)), (cx, y0 + h, cz)],
                     [(0, 0), (seg / tile, 0), (seg / 2 / tile, sl / tile)])

    def pyramid(self, page, cx, cz, w, y0, h, tile=3.0):
        c = [(cx - w / 2, cz - w / 2), (cx + w / 2, cz - w / 2), (cx + w / 2, cz + w / 2), (cx - w / 2, cz + w / 2)]
        sl = math.hypot(w / 2, h)
        for i in range(4):
            a, b = c[i], c[(i + 1) % 4]
            self.tri(page, [(a[0], y0, a[1]), (b[0], y0, b[1]), (cx, y0 + h, cz)],
                     [(0, 0), (w / tile, 0), (w / 2 / tile, sl / tile)])

    def slab(self, page, x0, x1, z0, z1, y0, y1, tile=4.0):
        """a closed thin box (sail, canopy, post)"""
        w, d = x1 - x0, z1 - z0
        self.box((page,) * 4, (x0 + x1) / 2, (z0 + z1) / 2, w, d, y0, y1, tile, top=page)
        self.quad(page, [(x0, y0, z0), (x1, y0, z0), (x1, y0, z1), (x0, y0, z1)],
                  [(0, 0), (w / tile, 0), (w / tile, d / tile), (0, d / tile)])

    def plank(self, page, pts, t, uvs):
        """a quad in a z = const plane made a closed plank `t` m thick (a windmill sail): both faces + 4 edges"""
        f = [(x, y, z - t / 2) for x, y, z in pts]
        k = [(x, y, z + t / 2) for x, y, z in pts]
        self.quad(page, f, uvs)
        self.quad(page, [k[1], k[0], k[3], k[2]], [uvs[1], uvs[0], uvs[3], uvs[2]])
        for i in range(4):
            j = (i + 1) % 4
            self.quad(page, [f[i], k[i], k[j], f[j]], [(0, 0), (0.05, 0), (0.05, 1), (0, 1)])

    # ---------- export ----------
    def prefab(self, name):
        xs = [v[0] for _p, f in self.faces for v in f]
        zs = [v[2] for _p, f in self.faces for v in f]
        ys = [v[1] for _p, f in self.faces for v in f]
        cx, cz, base = (min(xs) + max(xs)) / 2, (min(zs) + max(zs)) / 2, min(ys)
        local, light, cmds = [], [], []
        order = []                                    # one command per (page, tris|quads), tris first
        for page in sorted(set(p for p, _f in self.faces)):
            tris = [f for p, f in self.faces if p == page and len(f) == 3]
            quads = [f for p, f in self.faces if p == page and len(f) == 4]
            order.append((page, tris, quads))
        for page, tris, quads in order:
            for f in tris + quads:
                a, b, c = f[0], f[1], f[2]
                ux, uy, uz = b[0] - a[0], b[1] - a[1], b[2] - a[2]
                vx, vy, vz = c[0] - a[0], c[1] - a[1], c[2] - a[2]
                nx, ny, nz = uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx
                ln = math.sqrt(nx * nx + ny * ny + nz * nz) or 1.0
                lit = 0.55 + 0.45 * abs((nx * SUN[0] + ny * SUN[1] + nz * SUN[2]) / ln)
                g = max(0, min(255, int(200 * lit)))
                for v in f:
                    local.append(((v[0] - cx) * UPM, (v[1] - base) * UPM, (v[2] - cz) * UPM, v[3], v[4]))
                    light.append(0xFF000000 | (g << 16) | (g << 8) | g)
            cmds.append((page, len(tris), len(quads)))
        return {"name": name, "local": local, "light": light, "cmds": cmds, "level": LV,
                "fx": (max(xs) - min(xs)) * UPM, "fz": (max(zs) - min(zs)) * UPM,
                "height": (max(ys) - base) * UPM, "nface": len(self.faces)}


def lighthouse():
    m = Mesh()
    m.tower(P_WHITE, 0, 0, 3.0, 2.2, 0.0, 16.0, n=12, tile_w=3.0, tile_h=4.0)
    m.disc(P_SANDSTONE, 0, 0, 2.2, 16.0)
    m.slab(P_DARK, -2.8, 2.8, -2.8, 2.8, 16.0, 16.4)                     # gallery floor
    m.tower(P_DARK, 0, 0, 1.6, 1.6, 16.4, 18.6, n=8, tile_w=2.0, tile_h=2.0)   # lantern room
    m.cone(P_SIGN, 0, 0, 2.0, 18.6, 2.2, n=8)                             # red cap
    m.box((P_WHITE_DOOR, P_WHITE, P_WHITE, P_WHITE), 4.2, 0, 4.0, 4.0, 0.0, 3.2, tile=4.0)   # keeper's hut
    m.gable_roof(P_SLATE, 4.2, 0, 4.0, 4.0, 3.2, 1.4, over=0.3, end_page=P_WHITE)
    return m.prefab("B.lighthouse")


def windmill():
    m = Mesh()
    m.tower(P_SANDSTONE, 0, 0, 3.6, 2.6, 0.0, 11.0, n=10, tile_w=3.0, tile_h=3.0)
    m.cone(P_SLATE, 0, 0, 3.0, 11.0, 3.0, n=10)
    hub_z = -3.0
    for k in range(4):                                                    # sails in the x/y plane, in front
        a = math.radians(45 + 90 * k)
        L, W = 8.5, 1.6
        cx0, cy0 = 0.0, 11.0
        ex, ey = math.cos(a), math.sin(a)
        px, py = -ey * W / 2, ex * W / 2
        p0 = (cx0 + px * 0.2, cy0 + py * 0.2, hub_z)
        pts = [(cx0 + ex * 1.0 - px, cy0 + ey * 1.0 - py, hub_z), (cx0 + ex * L - px, cy0 + ey * L - py, hub_z),
               (cx0 + ex * L + px, cy0 + ey * L + py, hub_z), (cx0 + ex * 1.0 + px, cy0 + ey * 1.0 + py, hub_z)]
        m.plank(P_LATTICE, pts, 0.15, [(0, 0), (L / 2, 0), (L / 2, 1), (0, 1)])
    m.slab(P_DARK, -0.4, 0.4, -3.1, -2.5, 10.6, 11.4)                     # hub
    m.box((P_STONE_DOOR, P_DRYSTONE, P_DRYSTONE, P_DRYSTONE), 0, 5.5, 5.0, 3.5, 0.0, 2.8)    # store
    m.gable_roof(P_SLATE, 0, 5.5, 5.0, 3.5, 2.8, 1.2, over=0.3, end_page=P_DRYSTONE)
    return m.prefab("B.windmill")


def water_tower():
    m = Mesh()
    for sx in (-2.4, 2.4):
        for sz in (-2.4, 2.4):
            m.slab(P_CORRUGATED, sx - 0.25, sx + 0.25, sz - 0.25, sz + 0.25, 0.0, 11.0)
    m.slab(P_CORRUGATED, -2.4, 2.4, -2.55, -2.25, 5.0, 5.4)              # bracing
    m.slab(P_CORRUGATED, -2.4, 2.4, 2.25, 2.55, 5.0, 5.4)
    m.disc(P_CORRUGATED, 0, 0, 3.6, 11.0)                                 # tank floor
    m.tower(P_CORRUGATED, 0, 0, 3.6, 3.6, 11.0, 15.5, n=12, tile_w=3.0, tile_h=3.0)
    m.cone(P_SLATE, 0, 0, 3.8, 15.5, 1.8, n=12)
    return m.prefab("B.watertower")


def barn():
    m = Mesh()
    m.box((P_STONE_DOOR, P_DRYSTONE, P_STONE_WIN, P_DRYSTONE), 0, 0, 14.0, 8.0, 0.0, 5.0, tile=4.0)
    m.gable_roof(P_CORRUGATED, 0, 0, 14.0, 8.0, 5.0, 3.2, over=0.5, end_page=P_DRYSTONE)
    m.box((P_CORRUGATED,) * 4, -9.5, 1.0, 5.0, 6.0, 0.0, 3.6, tile=3.0)   # lean-to shed
    m.gable_roof(P_CORRUGATED, -9.5, 1.0, 5.0, 6.0, 3.6, 1.2, over=0.3)
    return m.prefab("B.barn")


def chapel():
    m = Mesh()
    m.box((P_SANDSTONE,) * 4, 0, 0, 7.0, 13.0, 0.0, 6.0, tile=3.0)       # nave, long axis z
    # nave roof: ridge along z -> build with x/z swapped via a gable on a rotated box: emit manually
    over, rise = 0.5, 4.0
    x0, x1, z0, z1 = -3.5 - over, 3.5 + over, -6.5 - over, 6.5 + over
    sl = math.hypot(3.5 + over, rise)
    m.quad(P_SLATE, [(x0, 6.0, z1), (x0, 6.0, z0), (0, 6.0 + rise, z0), (0, 6.0 + rise, z1)],
           [(0, 0), ((z1 - z0) / 3, 0), ((z1 - z0) / 3, sl / 3), (0, sl / 3)])
    m.quad(P_SLATE, [(x1, 6.0, z0), (x1, 6.0, z1), (0, 6.0 + rise, z1), (0, 6.0 + rise, z0)],
           [(0, 0), ((z1 - z0) / 3, 0), ((z1 - z0) / 3, sl / 3), (0, sl / 3)])
    for z in (-6.5, 6.5):
        m.tri(P_SANDSTONE, [(-3.5, 6.0, z), (3.5, 6.0, z), (0, 6.0 + rise * 3.5 / (3.5 + over), z)],
              [(0, 0), (7 / 3, 0), (3.5 / 3, rise / 3)])
    m.box((P_SANDSTONE,) * 4, 0, -8.3, 3.6, 3.6, 0.0, 13.0, tile=3.0, top=P_SANDSTONE)   # tower
    m.pyramid(P_SLATE, 0, -8.3, 4.0, 13.0, 6.0)
    return m.prefab("B.chapel")


def cottage():
    m = Mesh()
    m.box((P_WHITE_DOOR, P_WHITE, P_WHITE_WIN, P_WHITE), 0, 0, 10.0, 6.5, 0.0, 5.2, tile=5.0)
    m.gable_roof(P_SLATE, 0, 0, 10.0, 6.5, 5.2, 2.6, over=0.6, end_page=P_WHITE)
    m.box((P_DRYSTONE,) * 4, 4.6, 0, 0.9, 0.9, 7.6, 9.0, tile=2.0, top=P_DARK)   # chimney stack
    return m.prefab("B.cottage")


def petrol_station():
    m = Mesh()
    for sx in (-4.5, 4.5):                                                  # canopy posts
        for sz in (-2.0, 2.0):
            m.slab(P_CORRUGATED, sx - 0.2, sx + 0.2, sz - 0.2, sz + 0.2, 0.0, 4.8)
    m.slab(P_SIGN, -6.0, 6.0, -3.2, 3.2, 4.8, 5.6)                          # canopy fascia (red / yellow)
    for sx in (-2.0, 2.0):                                                  # pumps
        m.slab(P_SIGN, sx - 0.4, sx + 0.4, -0.3, 0.3, 0.0, 1.8)
    m.box((P_SHOP, P_WHITE, P_WHITE, P_WHITE), 0, 7.0, 8.0, 5.0, 0.0, 3.4, tile=4.0, top=P_CORRUGATED)  # kiosk
    return m.prefab("B.petrol")


def built_pieces():
    return [lighthouse(), windmill(), water_tower(), barn(), chapel(), cottage(), petrol_station()]


if __name__ == "__main__":
    for p in built_pieces():
        print("%-14s faces=%-4d verts=%-4d cmds=%-3d %.1f x %.1f m, h %.1f m"
              % (p["name"], p["nface"], len(p["local"]), len(p["cmds"]), p["fx"] / UPM, p["fz"] / UPM,
                 p["height"] / UPM))
