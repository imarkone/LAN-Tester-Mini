"""
LAN Tester Mini - parametric enclosure (CadQuery).

Coordinate system = Waveshare ESP32-C5-Touch-LCD-2.8 STEP model:
  x+ : long board edge with BAT_PWR / RST / BOOT buttons and TF slot
  x- : long board edge with BAT / RTC / SPK connectors -> W5500 bay lies beyond it
  y- : short edge with USB-C, UART, I2C (RJ45 exits on this side too)
  y+ : short edge with the ESP32-C5 module antenna
  z  : up, cover glass top at z = 0.70

Parts (all exported as STL):
  tub     - bottom shell, printed floor down
  battery_cover - plate over the Li-ion cell, sits on the post shoulders
  frame   - display frame with snap skirt, printed top face down (already flipped)
  bay_cover - raised cover over the W5500 bay, printed standing on its antenna-side end
  button  - plunger (print 3)

Run:  python3 lan_tester_case.py [stl_dir] [step_dir]   (defaults: ../stl and ../step)
User-facing text (logo) lives in lan_tester_case_texts.csv.
"""
import csv
import os
import sys

import cadquery as cq

HERE = os.path.dirname(os.path.abspath(__file__))
CASE_DIR = os.path.dirname(HERE)
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(CASE_DIR, "stl")
STEP_OUT = sys.argv[2] if len(sys.argv) > 2 else os.path.join(CASE_DIR, "step")
# bold sans font for the logo; falls back to the CadQuery default font if missing
FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
if not os.path.exists(FONT):
    FONT = None

# Text constants are loaded from the language/text file (see CSV)
with open(os.path.join(HERE, "lan_tester_case_texts.csv"), newline="", encoding="utf-8") as fh:
    TEXTS = {row["key"]: row["value"] for row in csv.DictReader(fh)}

# ---------------------------------------------------------------- board data
GLASS_X = 25.27                      # half width of cover glass
GLASS_Y0, GLASS_Y1 = -39.53, 33.53
GLASS_TOP = 0.70
PCB_X1 = 24.98                       # PCB edge on the button side
STANDOFFS = [(-20.43, 27.11), (-20.44, -32.89), (20.56, -32.90), (20.57, 27.10)]
STANDOFF_BOTTOM = -9.51              # lowest point of the board assembly
BUTTON_Y = [3.625, 11.445, 19.26]    # BAT_PWR, RST, BOOT (actuator centres)
BUTTON_Z = -6.40
BUTTON_FACE_X = 24.90                # actuator face of the side switches
USB_Z = -7.17
UART_X = (-14.64, -8.29)
UART_Z = (-8.55, -5.45)
TF_Y = (-12.91, -1.56)
TF_Z = -6.20

# ---------------------------------------------------------------- general
WALL = 1.6
CLR = 0.25                           # clearance glass -> wall
CORNER_R = 3.0

# vertical stack
PLATE_T = 1.0
RAISE = 3.0                          # cable space under the board (spacer tubes on the plate)
PLATE_TOP = STANDOFF_BOTTOM - RAISE  # board standoffs rest on the plate spacers
PLATE_BOT = PLATE_TOP - PLATE_T      # -10.51
BATT = (29.5, 42.5, 7.75)            # measured battery W x L x H
BATT_POCKET = (30.3, 43.5)
FLOOR_TOP = PLATE_BOT - 8.6          # 8.6 mm battery space
FLOOR_BOT = FLOOR_TOP - WALL         # -20.71
FRAME_BOT = GLASS_TOP + 0.05         # frame underside, sits on tub walls
FRAME_T = 1.15
FRAME_TOP = FRAME_BOT + FRAME_T      # 1.90

# button plunger (RLCD principle, thinner flange)
FLANGE_T, FLANGE_W = 1.2, 5.7
KNOB_W = 3.7
BTN_HOLE = 4.0
BTN_GAP = 0.2                        # flange -> switch actuator at rest
BTN_RECESS = 0.6                     # outer recess around the buttons
WALL_XP_IN = BUTTON_FACE_X + BTN_GAP + FLANGE_T     # 26.30
WALL_XP_OUT = WALL_XP_IN + WALL                     # 27.90
KNOB_LEN = WALL - BTN_RECESS + 0.3                  # 1.3, knob 0.3 proud of recess floor

# display bay inner faces
WALL_YN_IN = GLASS_Y0 - CLR          # -39.78
WALL_YP_IN = GLASS_Y1 + CLR          # 33.78
WALL_YN_OUT = WALL_YN_IN - WALL
WALL_YP_OUT = WALL_YP_IN + WALL
PART_XP = -GLASS_X - CLR             # -25.52 partition (display side face)
PART_T = 1.2
PART_XN = PART_XP - PART_T           # -26.72

# W5500 module (measured)
W_PCB = (27.95, 55.5, 1.58)          # width (x), length (y), thickness
RJ_W, RJ_H_ABOVE_PCB_BOTTOM, RJ_OVERHANG, RJ_LEN = 16.08, 15.07, 3.3, 21.3
W_HOLE_EDGE = 2.6
W_BOSS_H = 3.5
W_CLR = 0.25
W_X1 = PART_XN - W_CLR               # module edge towards partition
W_X0 = W_X1 - W_PCB[0]
W_XC = (W_X0 + W_X1) / 2
ZONE_X_IN = W_X0 - W_CLR             # outer bay wall, inner face
ZONE_X_OUT = ZONE_X_IN - WALL
RJ_FRONT = WALL_YN_OUT + 0.3         # jack face 0.3 mm behind outer surface
W_Y0 = RJ_FRONT + RJ_OVERHANG        # PCB end at RJ45 side
W_Y1 = W_Y0 + W_PCB[1]
W_PCB_BOT = FLOOR_TOP + W_BOSS_H
W_PCB_TOP = W_PCB_BOT + W_PCB[2]
RJ_TOP = W_PCB_BOT + RJ_H_ABOVE_PCB_BOTTOM
W_HOLES = [(W_X1 - W_HOLE_EDGE, W_Y0 + W_HOLE_EDGE), (W_X0 + W_HOLE_EDGE, W_Y0 + W_HOLE_EDGE)]
LED_XY = (W_X1 - 2.1, W_Y1 - 8.9)    # red power LED (D1), estimated from photo

# speaker XYJ-XK01 20 x 30 x 6.5, flat under the lid, between header and RJ45
SPK = (20.6, 30.6, 6.5)
SPK_C = (W_XC - 0.65, (W_Y0 - RJ_OVERHANG + RJ_LEN + W_Y1 - 6.7) / 2)

# frame fixing screws M3 at the y+ end of the W5500 bay
M3_POS = [(ZONE_X_IN + 3.6, WALL_YP_IN - 3.4), (PART_XN - 3.6, WALL_YP_IN - 3.4)]
M3_BOSS_BOT = FRAME_BOT - 5.0

OUTER = (ZONE_X_OUT, WALL_XP_OUT, WALL_YN_OUT, WALL_YP_OUT)
HOLE_M25 = 3.4                       # M2.5 hole in the posts, with play to fine-align the board
HOLE_M3 = 3.7                        # M3 clearance as modelled
BOARD_SCREW_L = 10.0                 # M2.5 x 10 from below into the board standoffs
M3_SCREW_L = 10.0                    # M3 x 10 from below into the bay cover inserts
UART_BUMP_X0 = -28.0                 # outer end of the UART cable channel (W5500 bay corner)
# (wall, position along the wall); walls: xp = button side, yn = USB side, yp = antenna side, xn = W5500 side
FRAME_EARS = []                      # external screw ears: not used (kept for possible later use)
COVER_EARS = []

# raised W5500 bay cover (dupont connectors stay on the module)
DUPONT_TOP_FROM_BOTTOM = 27.5        # measured: outside bottom -> top of dupont housings
WIRE_BEND = 0.2                      # measured height already includes wire bends
BAY_ROOF_T = 1.6
BAY_ROOF_BOT = FLOOR_BOT + DUPONT_TOP_FROM_BOTTOM + WIRE_BEND
BAY_ROOF_TOP = BAY_ROOF_BOT + BAY_ROOF_T
STEP_X_IN = -GLASS_X - 0.25          # display-facing face of the step wall (-25.52)
STEP_X_OUT = STEP_X_IN - WALL        # bay-side face of the step wall
FRAME_STRIP_X = STEP_X_OUT - 1.6     # display frame reaches under the step wall
LEDGE_W, LEDGE_H = 1.2, 2.0          # inner ledge on bay cover walls carrying snap tabs
SLOPE_X_START = -39.5               # roof stays flat over the dupont block (x < -42)
SLOPE_END_TOP = 3.5                  # roof height at the step next to the display
BAY_SNAP_X = PART_XN - 3.7
# external screw ears ("balconies"): pilasters on the tub with M2.5x5x3.5 inserts,
# matching tabs on the frame / bay cover, M2.5x6 screws from the top
EAR_R = 3.0                          # pilaster / tab radius
EAR_OFF = 2.0                        # ear centre distance outside the outer wall face
EAR_INSERT_D, EAR_INSERT_DEPTH = 3.3, 5.6
EAR_HOLE = 3.0                       # M2.5 clearance in frame / cover tabs
COVER_EAR_T = 2.0
# snap-fit: bumps on the tub outer wall, windows in the frame skirt / bay cover tab
SNAP_TAB_W, SNAP_TAB_DEPTH = 7.0, 5.0          # local skirt tab (deeper than the plain skirt)
SNAP_WIN_W, SNAP_WIN_H = 5.0, 1.4              # window in the tab
SNAP_WIN_TOP = 0.75 - 2.4                      # z of the window top edge (board coordinates)
SNAP_BUMP_W, SNAP_BUMP_H, SNAP_BUMP_P = 4.0, 1.2, 0.55   # bump width, height, protrusion
# (wall, position along the wall); xp = button side, yn = USB side, yp = antenna side
FRAME_SNAPS = [("xp", -30.0), ("xp", 28.0), ("yn", 15.0), ("yp", -15.0), ("yp", 15.0)]
COVER_SNAP_X = -53.2                           # bay cover snap on the RJ45 wall, beside the jack opening
# stepped posts: thick part below the battery cover, thin part through it up to the board
POST_D_LOW, POST_D_HIGH, BATT_COVER_HOLE = 7.5, 6.0, 6.4
# display frame skirt + glass stop
SKIRT_T, SKIRT_GAP, SKIRT_DEPTH = 1.2, 0.15, 2.4
GLASS_STOP_T, GLASS_STOP_GAP, GLASS_STOP_DEPTH = 1.0, 0.15, 1.5          # bay cover snap tab on the y- wall (fits the existing tub pocket)


# ---------------------------------------------------------------- helpers
def box(x0, x1, y0, y1, z0, z1):
    return cq.Workplane("XY").box(x1 - x0, y1 - y0, z1 - z0).translate(
        ((x0 + x1) / 2, (y0 + y1) / 2, (z0 + z1) / 2))


def rbox(x0, x1, y0, y1, z0, z1, r):
    b = box(x0, x1, y0, y1, z0, z1)
    return b.edges("|Z").fillet(r) if r > 0 else b


def cyl(x, y, z0, z1, d):
    return cq.Workplane("XY").circle(d / 2).extrude(z1 - z0).translate((x, y, z0))


def _snap_frame(wall, pos):
    """Return (axis, sign, wall outer coordinate) for a wall id."""
    x0, x1, y0, y1 = OUTER
    return {"xp": ("x", 1, x1), "xn": ("x", -1, x0), "yn": ("y", -1, y0), "yp": ("y", 1, y1)}[wall]


def _wall_box(wall, pos, d0, d1, w, z0, z1):
    """Box between outward distances d0..d1 from the wall outer face, width w centred at pos."""
    axis, sg, c = _snap_frame(wall, pos)
    a0, a1 = sorted((c + sg * d0, c + sg * d1))
    if axis == "x":
        return box(a0, a1, pos - w / 2, pos + w / 2, z0, z1)
    return box(pos - w / 2, pos + w / 2, a0, a1, z0, z1)


def snap_bump(wall, pos):
    """Bump on the tub outer wall, lead-in chamfer on top, flat catch below."""
    z1 = SNAP_WIN_TOP - 0.1
    b = _wall_box(wall, pos, -0.5, SNAP_BUMP_P, SNAP_BUMP_W, z1 - SNAP_BUMP_H, z1)
    axis, sg, _ = _snap_frame(wall, pos)
    sel = (">Z and " + (">" if sg > 0 else "<") + axis.upper())
    return b.edges(sel).chamfer(SNAP_BUMP_P - 0.05, SNAP_BUMP_H * 0.7)


def snap_tab(wall, pos, top_z=None):
    """Local skirt tab reaching SNAP_TAB_DEPTH below the tub rim."""
    z1 = FRAME_BOT if top_z is None else top_z
    return _wall_box(wall, pos, SKIRT_GAP, SKIRT_GAP + SKIRT_T, SNAP_TAB_W, FRAME_BOT - SNAP_TAB_DEPTH, z1)


def snap_window(wall, pos):
    return _wall_box(wall, pos, SKIRT_GAP - 0.5, SKIRT_GAP + SKIRT_T + 0.5, SNAP_WIN_W,
                     SNAP_WIN_TOP - SNAP_WIN_H, SNAP_WIN_TOP)


def ear_center(wall, pos):
    x0, x1, y0, y1 = OUTER
    if wall == "xp":
        return x1 + EAR_OFF, pos
    if wall == "xn":
        return x0 - EAR_OFF, pos
    if wall == "yn":
        return pos, y0 - EAR_OFF
    return pos, y1 + EAR_OFF


def ear_body(wall, pos, z0, z1):
    """Round ear plus a bridge back into the wall."""
    cx, cy = ear_center(wall, pos)
    e = cyl(cx, cy, z0, z1, 2 * EAR_R)
    x0, x1, y0, y1 = OUTER
    if wall in ("xp", "xn"):
        xw = x1 - 0.5 if wall == "xp" else x0 + 0.5
        e = e.union(box(min(cx, xw), max(cx, xw), cy - EAR_R, cy + EAR_R, z0, z1))
    else:
        yw = y0 + 0.5 if wall == "yn" else y1 - 0.5
        e = e.union(box(cx - EAR_R, cx + EAR_R, min(cy, yw), max(cy, yw), z0, z1))
    return e


def outline(z0, z1, grow=0.0):
    x0, x1, y0, y1 = OUTER
    return rbox(x0 - grow, x1 + grow, y0 - grow, y1 + grow, z0, z1, CORNER_R + grow)


# ---------------------------------------------------------------- tub
def make_tub():
    shell = outline(FLOOR_BOT, FRAME_BOT).faces("<Z").chamfer(0.6)
    # display bay cavity
    cav = box(PART_XP, WALL_XP_IN, WALL_YN_IN, WALL_YP_IN, FLOOR_TOP, FRAME_BOT + 1)
    # W5500 bay cavity (merges with display bay above the partition)
    cav = cav.union(box(ZONE_X_IN, PART_XP, WALL_YN_IN, WALL_YP_IN, FLOOR_TOP, FRAME_BOT + 1))
    tub = shell.cut(cav)
    # partition rib up to the plate underside
    tub = tub.union(box(PART_XN, PART_XP, WALL_YN_IN, WALL_YP_IN, FLOOR_TOP, PLATE_BOT))

    # posts for board screws (M2.5x10 from below into board standoffs)
    for x, y in STANDOFFS:
        tub = tub.union(cyl(x, y, FLOOR_TOP, PLATE_BOT, POST_D_LOW))
        tub = tub.union(cyl(x, y, PLATE_BOT - 0.01, STANDOFF_BOTTOM, POST_D_HIGH))
    # battery corner guides
    bx, by = BATT_POCKET
    bcx, bcy = 0.0, -2.9
    gh = FLOOR_TOP + 3.0
    for sx in (-1, 1):
        for sy in (-1, 1):
            # corner point just outside the pocket
            cx, cy = bcx + sx * bx / 2, bcy + sy * by / 2
            leg_y = box(min(cx, cx + sx), max(cx, cx + sx), min(cy + sy, cy - sy * 5), max(cy + sy, cy - sy * 5),
                        FLOOR_TOP, gh)
            leg_x = box(min(cx + sx, cx - sx * 5), max(cx + sx, cx - sx * 5), min(cy, cy + sy), max(cy, cy + sy),
                        FLOOR_TOP, gh)
            tub = tub.union(leg_y).union(leg_x)
    # W5500 bosses for M2.5 heat inserts (3.5 OD x 3)
    for x, y in W_HOLES:
        tub = tub.union(cyl(x, y, FLOOR_TOP, W_PCB_BOT, 6.5))
    # far-end support pads under the module PCB (clear of header pins)
    tub = tub.union(box(W_X1 - 3.5, W_X1 - 0.5, W_Y1 - 6, W_Y1 - 2, FLOOR_TOP, W_PCB_BOT))
    tub = tub.union(box(W_X0 + 0.5, W_X0 + 3.5, W_Y1 - 22, W_Y1 - 18, FLOOR_TOP, W_PCB_BOT))
    # M3 frame screw columns
    for x, y in M3_POS:
        tub = tub.union(cyl(x, y, FLOOR_TOP, M3_BOSS_BOT - 0.1, 8.5))
    # button plunger sockets (ribs around flange)
    for y in BUTTON_Y:
        s = box(WALL_XP_IN - 1.0, WALL_XP_IN, y - 3.8, y + 3.8, BUTTON_Z - 3.8, BUTTON_Z + 3.8)
        s = s.cut(box(WALL_XP_IN - 1.1, WALL_XP_IN + 0.1, y - 3.0, y + 3.0, BUTTON_Z - 3.0, BUTTON_Z + 3.0))
        tub = tub.union(s)
    # UART cable bump on the y- wall
    # runs from the UART connector to the W5500 bay corner, slanted end towards the bay
    ux1 = UART_X[1] + 0.7 + WALL
    yb, yt = WALL_YN_OUT + 0.5, WALL_YN_OUT - 2.4
    pts = [(UART_BUMP_X0 - 2.9, yb), (UART_BUMP_X0, yt), (ux1, yt), (ux1, yb)]
    bump = cq.Workplane("XY").workplane(offset=FLOOR_BOT).polyline(pts).close().extrude(-3.0 - FLOOR_BOT)
    tub = tub.union(bump)
    sh = WALL * 2 ** 0.5
    yi0, yi1 = yt + WALL, yb + 0.6
    pts_in = [(UART_BUMP_X0 + sh - WALL, yi0), (ux1 - WALL, yi0), (ux1 - WALL, yi1),
              (UART_BUMP_X0 + sh - (yi1 - yt), yi1)]
    inner = (cq.Workplane("XY").workplane(offset=FLOOR_TOP).polyline(pts_in).close()
             .extrude(-3.0 - WALL - FLOOR_TOP))
    tub = tub.cut(inner.union(box(UART_BUMP_X0 - 1.0, ux1 - WALL, WALL_YN_IN - 0.5, WALL_YN_IN + 0.5,
                                  FLOOR_TOP, -3.0 - WALL)))

    # ---- cuts
    # board screw counterbores + holes
    for x, y in STANDOFFS:
        tub = tub.cut(cyl(x, y, FLOOR_BOT - 1, STANDOFF_BOTTOM + 1, HOLE_M25))
        tub = tub.cut(cyl(x, y, FLOOR_BOT - 1, STANDOFF_BOTTOM + 3.0 - BOARD_SCREW_L, 5.2))
    # M3 frame screws: hole + deep counterbore (M3x10)
    for x, y in M3_POS:
        tub = tub.cut(cyl(x, y, FLOOR_BOT - 1, M3_BOSS_BOT + 1, HOLE_M3))
        tub = tub.cut(cyl(x, y, FLOOR_BOT - 1, M3_BOSS_BOT + 4.5 - M3_SCREW_L, 6.2))
    # W5500 insert holes
    for x, y in W_HOLES:
        tub = tub.cut(cyl(x, y, FLOOR_BOT + 0.4, W_PCB_BOT + 1, 3.3))
    # RJ45 opening
    tub = tub.cut(box(W_XC - RJ_W / 2 - 0.3, W_XC + RJ_W / 2 + 0.3, WALL_YN_OUT - 1, WALL_YN_IN + 1,
                      W_PCB_TOP - 0.2, RJ_TOP + 0.4))
    # USB-C: through opening + outer recess for the plug overmold
    tub = tub.cut(box(-4.9, 4.9, WALL_YN_OUT - 1, WALL_YN_IN + 1, USB_Z - 2.0, USB_Z + 2.0).edges("|Y").fillet(1.2))
    tub = tub.cut(box(-6.0, 6.0, WALL_YN_OUT - 1, WALL_YN_OUT + 1.0, USB_Z - 3.6, USB_Z + 3.6).edges("|Y").fillet(2.0))
    # TF slot opening + finger notch
    tub = tub.cut(box(WALL_XP_IN - 1, WALL_XP_OUT + 1, TF_Y[0] - 0.3, TF_Y[1] + 0.3, TF_Z - 1.3, TF_Z + 1.2))
    tub = tub.cut(cyl(0, 0, -0.8, 1.0, 9.0).rotate((0, 0, 0), (0, 1, 0), 90).translate(
        (WALL_XP_OUT, (TF_Y[0] + TF_Y[1]) / 2, TF_Z)))
    # buttons: outer recess + square holes
    tub = tub.cut(rbox(WALL_XP_OUT - BTN_RECESS, WALL_XP_OUT + 1, BUTTON_Y[0] - 4.2, BUTTON_Y[-1] + 4.2,
                       BUTTON_Z - 4.2, BUTTON_Z + 4.2, 0).edges("|X").fillet(2.0))
    for y in BUTTON_Y:
        tub = tub.cut(box(WALL_XP_IN - 1, WALL_XP_OUT + 1, y - BTN_HOLE / 2, y + BTN_HOLE / 2,
                          BUTTON_Z - BTN_HOLE / 2, BUTTON_Z + BTN_HOLE / 2))
    # snap pockets for the frame hooks (x+ wall: 2, y- wall in W5500 bay: 1)
    tub = tub.cut(box(PART_XN - 5.6, PART_XN - 0.6, WALL_YN_IN - 0.6, WALL_YN_IN + 0.1,
                      FRAME_BOT - 3.6, FRAME_BOT - 2.4))
    # snap bumps on the outer wall (frame skirt + bay cover at the RJ45 end)
    for wall, pos in FRAME_SNAPS + [("yn", COVER_SNAP_X)]:
        tub = tub.union(snap_bump(wall, pos))
    # screw pilasters with M2.5 inserts on top
    for wall, pos in FRAME_EARS + COVER_EARS:
        cx, cy = ear_center(wall, pos)
        tub = tub.union(ear_body(wall, pos, FLOOR_BOT, FRAME_BOT).edges("<Z").chamfer(0.5))
        tub = tub.cut(cyl(cx, cy, FRAME_BOT - EAR_INSERT_DEPTH, FRAME_BOT + 1, EAR_INSERT_D))
    return tub


# ---------------------------------------------------------------- plate
def make_plate():
    p = box(PART_XP + 0.1, WALL_XP_IN - 1.1, WALL_YN_IN + 0.1, WALL_YP_IN - 0.1, PLATE_BOT, PLATE_TOP)
    # only holes: it sits on the post shoulders, the thin post part passes through
    for x, y in STANDOFFS:
        p = p.cut(cyl(x, y, PLATE_BOT - 1, PLATE_TOP + 1, BATT_COVER_HOLE))
    # notch for the battery cable towards the BAT connector
    p = p.cut(box(PART_XP - 1, PART_XP + 3.5, -28.5, -20.0, PLATE_BOT - 1, PLATE_TOP + 1))
    # notch around the UART bump area (plug + wires drop here)
    p = p.cut(box(UART_X[0] - 1.5, UART_X[1] + 1.5, WALL_YN_IN - 1, WALL_YN_IN + 2.5, PLATE_BOT - 1, PLATE_TOP + 1))
    return p


# ---------------------------------------------------------------- frame
def hex_grille(x0, x1, y0, y1, z0, z1, d=2.4, web=1.2):
    """Honeycomb holes, d = flat-to-flat size, web = wall between neighbouring holes.

    Hexagons are rotated 30 deg so that flat faces point at the neighbours along x
    and along the 60 deg diagonals -> every web has the full 'web' thickness.
    """
    pitch_x = d + web
    pitch_y = pitch_x * 0.8660254
    r_circ = d / 1.7320508           # circumradius from flat-to-flat size
    pts = []
    row = 0
    y = y0 + r_circ
    while y <= y1 - r_circ:
        off = (pitch_x / 2) if row % 2 else 0.0
        x = x0 + d / 2 + off
        while x <= x1 - d / 2:
            pts.append((x, y))
            x += pitch_x
        y += pitch_y
        row += 1
    hexes = None
    for (px, py) in pts:
        h = (cq.Workplane("XY").polygon(6, 2 * r_circ).extrude(z1 - z0)
             .rotate((0, 0, 0), (0, 0, 1), 30).translate((px, py, z0)))
        hexes = h if hexes is None else hexes.union(h)
    return hexes


def make_frame():
    """Display frame: flat, covers the display bay and a strip under the bay cover step wall."""
    x0, x1, y0, y1 = OUTER
    f = outline(FRAME_BOT, FRAME_TOP).faces(">Z").edges().chamfer(0.6)
    f = f.intersect(box(FRAME_STRIP_X, x1 + 1, y0 - 1, y1 + 1, FRAME_BOT - 1, FRAME_TOP + 1))
    # display window with 45 deg chamfer towards the glass
    wx, wy0, wy1 = 23.4, -31.0, 31.0
    win = (cq.Workplane("XY").workplane(offset=FRAME_BOT - 0.01)
           .rect(2 * wx, wy1 - wy0).extrude(FRAME_T + 0.02, taper=-45)
           .translate((0, (wy0 + wy1) / 2, 0)))
    f = f.cut(win)
    # clearance around the bay cover M3 boss that sits over the strip
    for x, y in M3_POS:
        f = f.cut(cyl(x, y, FRAME_BOT - 1, FRAME_TOP + 1, 7.2))
        f = f.cut(box(x - 2.3, x + 2.3, y, WALL_YP_IN + 0.3, FRAME_BOT - 1, FRAME_TOP + 1))
    # outer skirt over the tub walls (L profile) on the button, USB and antenna sides
    skirt_out = SKIRT_GAP + SKIRT_T
    ring = outline(FRAME_BOT - SKIRT_DEPTH, FRAME_TOP, grow=skirt_out).faces(">Z").edges().chamfer(0.6)
    ring = ring.cut(outline(FRAME_BOT - SKIRT_DEPTH - 1, FRAME_BOT, grow=SKIRT_GAP))
    ring = ring.cut(outline(FRAME_BOT - 1, FRAME_TOP + 1))
    ring = ring.intersect(box(FRAME_STRIP_X, x1 + skirt_out + 1, y0 - skirt_out - 1, y1 + skirt_out + 1,
                              FRAME_BOT - SKIRT_DEPTH - 1, FRAME_TOP + 1))
    f = f.union(ring)
    # deeper skirt tabs with snap windows
    for wall, pos in FRAME_SNAPS:
        f = f.union(snap_tab(wall, pos))
        f = f.cut(snap_window(wall, pos))
    # glass stop: keeps the board from sliding towards the W5500 bay during assembly
    gx1 = -GLASS_X - GLASS_STOP_GAP
    f = f.union(box(gx1 - GLASS_STOP_T, gx1, GLASS_Y0 + 1.5, GLASS_Y1 - 1.5,
                    FRAME_BOT - GLASS_STOP_DEPTH, FRAME_BOT + 0.01))
    return f


def _prism_xz(pts, y0, y1):
    """Extrude a closed (x, z) profile along y from y0 to y1."""
    w = cq.Workplane("XY").polyline(pts).close().extrude(y1 - y0)
    return w.rotate((0, 0, 0), (1, 0, 0), 90).translate((0, y1, 0))


def make_bay_cover():
    """Raised cover over the W5500 bay.

    Flat roof over the dupont connectors, then a rounded slope down towards the display
    (finger room along the display edge). Its step wall clamps the display frame strip.
    """
    x0, x1, y0, y1 = OUTER
    top = BAY_ROOF_TOP
    xs, x_step = SLOPE_X_START, STEP_X_IN
    t = BAY_ROOF_T
    if top - SLOPE_END_TOP >= 2.0:
        # flat roof over the duponts, rounded slope down towards the display
        m = (SLOPE_END_TOP - top) / (x_step - xs)
        k = (1 + m * m) ** 0.5
        outer_pts = [(ZONE_X_OUT - 1, FRAME_BOT), (ZONE_X_OUT - 1, top), (xs, top),
                     (x_step, SLOPE_END_TOP), (x_step, FRAME_BOT)]
        env = _prism_xz(outer_pts, y0 - 1, y1 + 1)
        env = env.edges("|Y").edges(cq.selectors.NearestToPointSelector((xs, 0, top))).fillet(6.0)
        env = env.edges("|Y").edges(cq.selectors.NearestToPointSelector((x_step, 0, SLOPE_END_TOP))).fillet(1.2)
        xs_i = xs + t * (k - 1) / m
        z_step_i = top + m * (STEP_X_OUT - xs) - t * k
        inner_pts = [(ZONE_X_IN, FRAME_BOT - 1), (ZONE_X_IN, top - t), (xs_i, top - t),
                     (STEP_X_OUT, z_step_i), (STEP_X_OUT, FRAME_BOT - 1)]
    else:
        # hump too low for a useful slope: flat roof with a large round towards the display
        outer_pts = [(ZONE_X_OUT - 1, FRAME_BOT), (ZONE_X_OUT - 1, top), (x_step, top), (x_step, FRAME_BOT)]
        env = _prism_xz(outer_pts, y0 - 1, y1 + 1)
        r = min(3.0, top - FRAME_TOP - 0.3)
        env = env.edges("|Y").edges(cq.selectors.NearestToPointSelector((x_step, 0, top))).fillet(r)
        xs_i = xs
        inner_pts = [(ZONE_X_IN, FRAME_BOT - 1), (ZONE_X_IN, top - t), (STEP_X_OUT, top - t),
                     (STEP_X_OUT, FRAME_BOT - 1)]
    plan = outline(FRAME_BOT, top + 1).edges(">Z").fillet(1.5)
    c = env.intersect(plan)
    env_raw = env

    c = c.cut(_prism_xz(inner_pts, WALL_YN_IN, WALL_YP_IN))
    # the part above the display frame strip starts at the frame top (rabbet)
    c = c.cut(box(FRAME_STRIP_X - 0.05, x_step + 1, y0 - 1, y1 + 1, FRAME_BOT - 1, FRAME_TOP + 0.05))
    # inner ledge + snap tab on the y- wall
    c = c.union(box(ZONE_X_IN - 0.01, FRAME_STRIP_X - 0.1, WALL_YN_IN - 0.01, WALL_YN_IN + LEDGE_W,
                    FRAME_BOT, FRAME_BOT + LEDGE_H))
    cc = BAY_SNAP_X
    tab = box(cc - 1.5, cc + 1.5, WALL_YN_IN + 0.1, WALL_YN_IN + 0.9, FRAME_BOT - 4.0, FRAME_BOT + 0.5)
    tab = tab.union(box(cc - 1.5, cc + 1.5, WALL_YN_IN - 0.35, WALL_YN_IN + 0.1,
                        FRAME_BOT - 3.5, FRAME_BOT - 2.5).edges("<Z and <Y").chamfer(0.3))
    c = c.union(tab)
    # outer snap tab at the RJ45 end (lowest pressure there); joined to the cover by a lug
    c = c.union(snap_tab("yn", COVER_SNAP_X, top_z=FRAME_BOT + 2.0))
    c = c.union(_wall_box("yn", COVER_SNAP_X, -0.3, SKIRT_GAP + 0.01, SNAP_TAB_W, FRAME_BOT, FRAME_BOT + 2.0))
    c = c.cut(snap_window("yn", COVER_SNAP_X))
    # M3 insert bosses hanging from the roof / slope
    # clip only against the roof/slope surface, the boss continues below the cover rim
    clip = env_raw.union(box(x0 - 1, x1 + 1, y0 - 1, y1 + 1, M3_BOSS_BOT - 1, FRAME_BOT + 0.01))
    for x, y in M3_POS:
        c = c.union(cyl(x, y, M3_BOSS_BOT, top, 6.6).intersect(clip))
        # web tying the boss to the y+ end wall (the cover prints standing on that wall)
        c = c.union(box(x - 2.0, x + 2.0, y, WALL_YP_IN + 0.1, FRAME_BOT, top).intersect(clip))
        c = c.union(box(x - 2.0, x + 2.0, y, WALL_YP_IN - 0.15, M3_BOSS_BOT, FRAME_BOT + 0.01))
        # blind hole for the M3x5x4.2 insert; screw tip (M3x10) stays inside the insert
        c = c.cut(cyl(x, y, M3_BOSS_BOT - 1, M3_BOSS_BOT + 5.2, 4.0))
    # speaker grille on the flat roof
    sx, sy = SPK_C
    gy0, gy1 = sy - SPK[1] / 2 + 0.6, sy + SPK[1] / 2 - 0.6
    c = c.cut(hex_grille(ZONE_X_IN + 1.5, xs_i - 1.5, gy0, gy1, top - t - 1, top + 1))
    # LED window (vertical hole through the slope)
    c = c.cut(cyl(LED_XY[0], LED_XY[1], FRAME_BOT, top + 1, 2.2))
    # logo on the flat roof, reading along the long edge
    lx = (ZONE_X_OUT + xs_i) / 2
    ly = (gy1 + WALL_YP_IN) / 2 + 1.0
    logo = (cq.Workplane("XY").workplane(offset=top - 0.5)
            .text(TEXTS["logo_text"], 7.0, 0.6, fontPath=FONT, halign="center", valign="center")
            .rotate((0, 0, 0), (0, 0, 1), 90).translate((lx, ly, 0)))
    c = c.cut(logo)
    return c


# ---------------------------------------------------------------- button
def make_button():
    flange = box(0, FLANGE_T, -FLANGE_W / 2, FLANGE_W / 2, -FLANGE_W / 2, FLANGE_W / 2)
    flange = flange.edges("|X").fillet(0.3)
    knob = box(FLANGE_T - 0.01, FLANGE_T + KNOB_LEN, -KNOB_W / 2, KNOB_W / 2, -KNOB_W / 2, KNOB_W / 2)
    knob = knob.edges("|X").fillet(0.3).faces(">X").edges().fillet(0.2)
    return flange.union(knob)


def button_in_place(y):
    return make_button().translate((WALL_XP_IN - FLANGE_T, y, BUTTON_Z))


# ---------------------------------------------------------------- dummies for checks
def dummies():
    d = {}
    d["battery"] = box(-BATT[0] / 2, BATT[0] / 2, -2.9 - BATT[1] / 2, -2.9 + BATT[1] / 2,
                       FLOOR_TOP + 0.2, FLOOR_TOP + 0.2 + BATT[2])
    w = box(W_X0, W_X1, W_Y0, W_Y1, W_PCB_BOT, W_PCB_TOP)
    w = w.union(box(W_XC - RJ_W / 2, W_XC + RJ_W / 2, RJ_FRONT, RJ_FRONT + RJ_LEN, W_PCB_TOP, RJ_TOP))
    d["w5500"] = w
    d["duponts"] = box(W_X0 + 0.6, W_X0 + 13.4, W_Y1 - 6.5, W_Y1 - 0.5, W_PCB_TOP,
                       FLOOR_BOT + DUPONT_TOP_FROM_BOTTOM)
    d["speaker"] = box(SPK_C[0] - 10, SPK_C[0] + 10, SPK_C[1] - 15, SPK_C[1] + 15,
                       W_PCB_TOP + 4.3, W_PCB_TOP + 4.3 + SPK[2])
    return d


def main():
    os.makedirs(OUT, exist_ok=True)
    tub, plate, frame, btn = make_tub(), make_plate(), make_frame(), make_button()
    cover = make_bay_cover()
    # assembled-position STEP for checking
    asm = cq.Assembly()
    asm.add(tub, name="tub").add(plate, name="battery_cover").add(frame, name="frame").add(cover, name="bay_cover")
    for i, y in enumerate(BUTTON_Y):
        asm.add(button_in_place(y), name=f"button{i}")
    os.makedirs(STEP_OUT, exist_ok=True)
    asm.save(os.path.join(STEP_OUT, "LT_assembly.step"))
    def export_on_bed(wp, name, tol=0.02):
        bb = wp.val().BoundingBox()
        wp = wp.translate((-bb.center.x, -bb.center.y, -bb.zmin))
        cq.exporters.export(wp, os.path.join(OUT, name), tolerance=tol, angularTolerance=0.15)

    export_on_bed(tub, "LT_tub.stl")
    export_on_bed(plate, "LT_battery_cover.stl")
    # frame flipped: top face on the print bed
    export_on_bed(frame.rotate((0, 0, 0), (1, 0, 0), 180), "LT_frame.stl")
    # bay cover standing on its y+ end wall: constant profile, no overhangs
    export_on_bed(cover.rotate((0, 0, 0), (1, 0, 0), -90), "LT_bay_cover.stl")
    # three buttons lying on their flange (knob up)
    b1 = btn.rotate((0, 0, 0), (0, 1, 0), -90)
    btns = b1.union(b1.translate((9, 0, 0))).union(b1.translate((18, 0, 0)))
    export_on_bed(btns, "LT_button_x3.stl", tol=0.01)
    for k, v in {"tub": tub, "battery_cover": plate, "frame": frame, "bay_cover": cover}.items():
        bb = v.val().BoundingBox()
        print(f"{k}: {bb.xlen:.2f} x {bb.ylen:.2f} x {bb.zlen:.2f}  vol {v.val().Volume()/1000:.1f} cm3")
    return tub, plate, frame


if __name__ == "__main__":
    main()
