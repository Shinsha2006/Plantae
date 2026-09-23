"""Generate the Plantae AFE board.

Run with KiCad's bundled python:
  "D:/Main/KiCad/10.0/bin/python.exe" gen_board.py

Everything is data-driven from PARTS below. Placement first, routing in a
later pass, so the floorplan can be reviewed before copper is committed.
"""
import os
import pcbnew

FPLIB = "D:/Main/KiCad/10.0/share/kicad/footprints"
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "plantae-afe.kicad_pcb")

BOARD_W = 130.0
BOARD_H = 110.0

# Footprint shorthands
R = ("Resistor_THT", "R_Axial_DIN0207_L6.3mm_D2.5mm_P7.62mm_Horizontal")
CE = ("Capacitor_THT", "CP_Radial_D5.0mm_P2.50mm")          # 10 uF electrolytic
CC = ("Capacitor_THT", "C_Disc_D5.0mm_W2.5mm_P5.00mm")      # 100 nF / 33 nF ceramic
DIP8 = ("Package_DIP", "DIP-8_W7.62mm_Socket")
SKT = lambda n: ("Connector_PinSocket_2.54mm", "PinSocket_1x%02d_P2.54mm_Vertical" % n)
TERM2 = ("TerminalBlock_Phoenix", "TerminalBlock_Phoenix_MKDS-1-2-3.81_1x02_P3.81mm_Horizontal")
TP = ("TestPoint", "TestPoint_THTPad_D2.0mm_Drill1.0mm")
MH = ("MountingHole", "MountingHole_3.2mm_M3")
PTC = ("Fuse", "Fuse_Bourns_MF-RG300")

# ---------------------------------------------------------------- DevKit rows
# J1 carries every signal we use; J3 is ground only, so the 0.9"/1.0" dual row
# on the right side costs nothing in routing.
J1_NETS = ["+3V3", "+3V3", "RST", "IO4", "IO5", "IO6", "G7", "IO15", "IO16",
           "IO17", "G18", "SDA", "IO3", "", "SCL", "S0", "S1", "S2", "S3",
           "EN", "5VIN", "GND"]
J1_LABELS = ["3V3", "3V3", "RST", "IO4", "IO5", "IO6", "IO7*", "IO15", "IO16",
             "IO17", "IO18*", "IO8*", "IO3", "IO46", "IO9*", "IO10*", "IO11*",
             "IO12*", "IO13*", "IO14*", "5V", "GND"]

# The J3 row is NOT ground: only pins 1, 21 and 22 are. Everything else is a
# GPIO, and tying them to the pour would short eighteen of them to ground.
# Pins left blank are deliberately unconnected: 35/36/37 are wired to this
# module's PSRAM, 19/20 are USB, 0 and 45 are boot straps.
J3_NETS = ["GND", "IO43", "IO44", "IO1", "IO2", "IO42", "IO41", "IO40", "IO39",
           "IO38", "", "", "", "", "", "IO48", "IO47", "IO21", "", "",
           "GND", "GND"]
J3_LABELS = ["GND", "TX", "RX", "IO1", "IO2", "IO42", "IO41", "IO40", "IO39",
             "IO38", "IO37~", "IO36~", "IO35~", "IO0~", "IO45~", "IO48",
             "IO47", "IO21", "IO20~", "IO19~", "GND", "GND"]

DEV_X = 12.0
DEV_Y = 8.0
PITCH = 2.54

PARTS = []      # (ref, value, lib, fp, x, y, rot, {pad: net})


def add(ref, value, fp, x, y, rot=0, nets=None):
    PARTS.append((ref, value, fp[0], fp[1], x, y, rot, nets or {}))


# DevKit sockets ------------------------------------------------------------
# Two positions for the second row, 0.9" and 1.0" from the first, so either
# DevKit variant seats. Only one gets headers soldered in.
add("J1", "ESP32-S3 J1", SKT(22), DEV_X, DEV_Y, 0,
    {str(i + 1): J1_NETS[i] for i in range(22) if J1_NETS[i]})
add("J3A", "J3 row 0.9in", SKT(22), DEV_X + 22.86, DEV_Y, 0,
    {str(i + 1): J3_NETS[i] for i in range(22) if J3_NETS[i]})
add("J3B", "J3 row 1.0in", SKT(22), DEV_X + 25.4, DEV_Y, 0,
    {str(i + 1): J3_NETS[i] for i in range(22) if J3_NETS[i]})

# Breakout rows: every DevKit pin the board does not use is brought out here,
# next to its socket, so sensors can be added later without unplugging.
add("JB1", "J1 breakout", SKT(22), 6.5, DEV_Y, 0,
    {str(i + 1): J1_NETS[i] for i in range(22) if J1_NETS[i]})
add("JB3", "J3 breakout", SKT(22), 42.0, DEV_Y, 0,
    {str(i + 1): J3_NETS[i] for i in range(22) if J3_NETS[i]})

# Mux module: HW-178, 17 x 40 mm, channel pins on one long edge and control
# pins on the other, rows 15.24 mm apart. Both rows are laid out horizontally
# so the module drops straight in.
MUX_X, MUX_Y = 6.0, 66.0
MUX_ROW_GAP = 15.24
# Which channel pin the first control pin (GND) sits under, in hole pitches.
MUX_CTRL_OFFSET = 4 * 2.54
add("J_MUXA", "4067 C0-C15", SKT(16), MUX_X, MUX_Y, 90,
    {str(i + 1): "PA%d" % i for i in range(16)})
# Silkscreen order read off the module: GND VCC EN S0 S1 S2 S3 SIG
add("J_MUXB", "4067 ctrl", SKT(8), MUX_X + MUX_CTRL_OFFSET, MUX_Y + MUX_ROW_GAP, 90,
    {"1": "GND", "2": "+3V3", "3": "EN", "4": "S0", "5": "S1",
     "6": "S2", "7": "S3", "8": "SIG"})

# Supply, mid-rail, drive chain (column A) ----------------------------------
add("F1", "PTC 100mA", PTC, 58.0, 4.0, 0, {"1": "5VIN", "2": "+5V"})
add("C8", "10uF", CE, 70.0, 5.0, 0, {"1": "+5V", "2": "GND"})
add("R1", "10k 1%", R, 58.0, 9.0, 0, {"1": "+5V", "2": "DIV"})
add("R2", "10k 1%", R, 58.0, 13.0, 0, {"1": "DIV", "2": "GND"})
add("C1", "10uF", CE, 70.0, 11.0, 0, {"1": "DIV", "2": "GND"})
add("U1", "LM358", DIP8, 58.0, 21.0, 0,
    {"1": "MID", "2": "MID", "3": "DIV", "4": "GND",
     "5": "ND", "6": "DRV", "7": "DRV", "8": "+5V"})
add("C2", "100nF", CC, 71.0, 19.0, 0, {"1": "+5V", "2": "GND"})
add("R5", "1k", R, 58.0, 33.0, 0, {"1": "G18", "2": "FLT1"})
add("C4", "33nF", CC, 70.0, 33.0, 0, {"1": "FLT1", "2": "GND"})
add("R6", "1k", R, 58.0, 36.5, 0, {"1": "FLT1", "2": "FLT2"})
add("C5", "33nF", CC, 70.0, 36.5, 0, {"1": "FLT2", "2": "GND"})
add("R3", "47k 1%", R, 58.0, 40.0, 0, {"1": "FLT2", "2": "ND"})
add("R4", "1k 1%", R, 58.0, 44.0, 0, {"1": "ND", "2": "MID"})

# Amplifier and sensor dividers (column B) ----------------------------------
add("J_ADS", "ADS1115", SKT(10), 88.0, 5.0, 90,
    {"1": "+3V3", "2": "GND", "3": "SCL", "4": "SDA", "5": "GND",
     "7": "AOUT", "8": "MID", "9": "A2RAIL", "10": "A3NTC"})
add("J_SHT", "SHT41", SKT(4), 88.0, 10.0, 90,
    {"1": "+3V3", "2": "GND", "3": "SCL", "4": "SDA"})
add("U2", "AD620", DIP8, 90.0, 16.0, 0,
    {"1": "RG1", "2": "MID", "3": "SIG", "4": "GND",
     "5": "MID", "6": "AOUT", "7": "+5V", "8": "RG2"})
add("C3", "100nF", CC, 104.0, 14.0, 0, {"1": "+5V", "2": "GND"})
add("RG", "4.7k", R, 90.0, 29.0, 0, {"1": "RG1", "2": "RG2"})
add("R10", "330k", R, 90.0, 33.0, 0, {"1": "SIG", "2": "MID"})
add("R7", "10k 1%", R, 106.0, 20.0, 0, {"1": "+3V3", "2": "A2RAIL"})
add("R8", "10k 1%", R, 106.0, 24.0, 0, {"1": "A2RAIL", "2": "GND"})
add("C6", "100nF", CC, 118.0, 22.0, 0, {"1": "A2RAIL", "2": "GND"})
add("R9", "10k 1%", R, 106.0, 30.0, 0, {"1": "G7", "2": "A3NTC"})
add("C7", "100nF", CC, 118.0, 32.0, 0, {"1": "A3NTC", "2": "GND"})
add("J_NTC", "NTC", SKT(2), 122.0, 38.0, 0, {"1": "A3NTC", "2": "GND"})

# Channels: two columns of eight cells --------------------------------------
# Cell = Rref from the drive bus, 10 uF coupling cap, then Probe A. Reference
# channels carry their load resistor on the board so calibration never again
# depends on a resistor pushed into a breadboard.
REF_LOADS = {10: ("RS10", "0R short"), 12: ("RF12", "10k 0.1%"),
             13: ("RF13", "33k 1%"), 14: ("RF14", "68k 1%"),
             15: ("RF15", "100k 0.1%")}
CH_Y0, CH_STEP = 49.0, 6.4
# Channel number is assigned so the sixteen traces fan into the mux header
# without crossing: going down the board, the mux channels alternate between
# the left and right column. The silkscreen names each terminal, so the
# physical order never has to be remembered.
for i in range(16):
    row, col = i // 2, i % 2
    cx = 59.0 + col * 35.0
    cy = CH_Y0 + row * CH_STEP
    add("R%02d" % (20 + i), "10k 1%", R, cx, cy, 0, {"1": "DRV", "2": "RP%d" % i})
    add("C%02d" % (20 + i), "10uF", CE, cx + 10.5, cy, 0,
        {"1": "RP%d" % i, "2": "PA%d" % i})
    if i in REF_LOADS:
        ref, val = REF_LOADS[i]
        add(ref, val, R, cx + 20.0, cy, 0, {"1": "PA%d" % i, "2": "MID"})
# PA11 stays open on purpose: it is the noise-floor channel.

# Electrode terminals for C0..C9 along the bottom edge ----------------------
for i in range(10):
    add("J_P%d" % i, "CH%d" % i, TERM2, 12.0 + i * 9.2, 101.0, 0,
        {"1": "PA%d" % i, "2": "MID"})

# Test points, in the space under the DevKit --------------------------------
for n, (ref, netname) in enumerate([("TP1", "MID"), ("TP2", "ND"), ("TP3", "DRV"),
                                    ("TP4", "+5V"), ("TP5", "+3V3"), ("TP6", "GND"),
                                    ("TP7", "AOUT"), ("TP8", "SIG")]):
    add(ref, netname, TP, 98.0 + (n % 4) * 6.5, 38.0 + (n // 4) * 4.5, 0,
        {"1": netname})

for n, (x, y) in enumerate([(4, 4), (126, 4), (4, 106), (126, 106)]):
    add("H%d" % (n + 1), "M3", MH, float(x), float(y), 0, {})



# Header pin names, printed beside every pin so the board documents itself.
HEADER_LABELS = {
    "J_MUXB": ["GND", "VCC", "EN", "S0", "S1", "S2", "S3", "SIG"],
    "J_MUXA": ["C%d" % i for i in range(16)],
    "J_ADS": ["VDD", "GND", "SCL", "SDA", "ADDR", "ALRT", "A0", "A1", "A2", "A3"],
    "J_SHT": ["3V3", "GND", "SCL", "SDA"],
    "J_NTC": ["NTC", "GND"],
}
TP_LABELS = {"TP1": "MID", "TP2": "NODE D", "TP3": "DRIVE", "TP4": "+5V",
             "TP5": "3V3", "TP6": "GND", "TP7": "AD620 OUT", "TP8": "SIG"}


def add_text(board, text, x, y, size=0.8, rot=0, layer=None):
    t = pcbnew.PCB_TEXT(board)
    t.SetText(text)
    t.SetPosition(pcbnew.VECTOR2I(pcbnew.FromMM(x), pcbnew.FromMM(y)))
    t.SetLayer(pcbnew.F_SilkS if layer is None else layer)
    t.SetTextSize(pcbnew.VECTOR2I(pcbnew.FromMM(size), pcbnew.FromMM(size)))
    t.SetTextThickness(pcbnew.FromMM(0.12 if size < 1.2 else 0.2))
    if rot:
        t.SetTextAngle(pcbnew.EDA_ANGLE(rot * 10))
    board.Add(t)


HIDE_REF = (["J_P%d" % i for i in range(10)] + ["TP%d" % i for i in range(1, 9)]
            + ["RS10", "RF12", "RF13", "RF14", "RF15", "H1", "H2", "H3", "H4"])


def add_silkscreen(board):
    # Where a plain-language label is printed, the reference designator is just
    # clutter on top of it.
    for ref in HIDE_REF:
        fp = board.FindFootprintByReference(ref)
        if fp is not None:
            fp.Reference().SetVisible(False)

    for ref, labels in HEADER_LABELS.items():
        fp = board.FindFootprintByReference(ref)
        if fp is None:
            continue
        vertical = abs(fp.GetOrientationDegrees()) < 1.0
        for pad in fp.Pads():
            i = int(pad.GetNumber()) - 1
            if i >= len(labels):
                continue
            px = pcbnew.ToMM(pad.GetPosition().x)
            py = pcbnew.ToMM(pad.GetPosition().y)
            if vertical:
                add_text(board, labels[i], px - 3.4, py, 0.7)
            else:
                add_text(board, labels[i], px, py - 3.4, 0.7, rot=90)

    for ref, label in TP_LABELS.items():
        fp = board.FindFootprintByReference(ref)
        if fp is None:
            continue
        px = pcbnew.ToMM(fp.GetPosition().x)
        py = pcbnew.ToMM(fp.GetPosition().y)
        add_text(board, label, px, py + 3.4, 0.7)

    # Terminals: channel number, and which screw is which.
    for i in range(10):
        fp = board.FindFootprintByReference("J_P%d" % i)
        if fp is None:
            continue
        px = pcbnew.ToMM(fp.GetPosition().x)
        py = pcbnew.ToMM(fp.GetPosition().y)
        add_text(board, "CH%d" % i, px + 1.9, py - 6.2, 1.0)
        add_text(board, "A", px, py - 3.6, 0.7)
        add_text(board, "M", px + 3.81, py - 3.6, 0.7)

    for ref, note in (("RS10", "SHORT"), ("RF12", "10k REF"), ("RF13", "33k REF"),
                      ("RF14", "68k REF"), ("RF15", "100k REF")):
        fp = board.FindFootprintByReference(ref)
        if fp is None:
            continue
        add_text(board, note, pcbnew.ToMM(fp.GetPosition().x) + 3.8,
                 pcbnew.ToMM(fp.GetPosition().y) + 2.6, 0.7)

    add_text(board, "CH11 = noise floor:", 60.0, 46.0, 0.8)
    add_text(board, "leave R31 and C31 unfitted", 60.0, 48.0, 0.8)
    fp = board.FindFootprintByReference("R31")
    if fp is not None:
        add_text(board, "DNP", pcbnew.ToMM(fp.GetPosition().x) + 3.8,
                 pcbnew.ToMM(fp.GetPosition().y) + 2.6, 0.7)
    add_text(board, "PLANTAE AFE rev A", 24.0, 90.0, 1.8)
    add_text(board, "16-channel bio-impedance front end", 24.0, 93.0, 0.9)


def check_overlaps(board):
    """Courtyard-level overlap check, so layout errors surface before DRC."""
    boxes = []
    for fp in board.GetFootprints():
        bb = fp.GetBoundingBox(False, False)
        boxes.append((fp.GetReference(),
                      bb.GetLeft(), bb.GetTop(), bb.GetRight(), bb.GetBottom()))
    bad = []
    for i in range(len(boxes)):
        for j in range(i + 1, len(boxes)):
            a, b = boxes[i], boxes[j]
            if {a[0], b[0]} == {"J3A", "J3B"}:
                continue    # deliberate: the two DevKit row spacings, both GND
            if a[1] < b[3] and b[1] < a[3] and a[2] < b[4] and b[2] < a[4]:
                bad.append((a[0], b[0]))
    return bad

def main():
    board = pcbnew.BOARD()
    nets = {}

    def net(name):
        if name not in nets:
            n = pcbnew.NETINFO_ITEM(board, name)
            board.Add(n)
            nets[name] = n
        return nets[name]

    for ref, value, lib, fpname, x, y, rot, padnets in PARTS:
        fp = pcbnew.FootprintLoad(os.path.join(FPLIB, lib + ".pretty"), fpname)
        if fp is None:
            raise RuntimeError("missing footprint %s:%s" % (lib, fpname))
        fp.SetReference(ref)
        fp.SetValue(value)
        fp.SetPosition(pcbnew.VECTOR2I(pcbnew.FromMM(x), pcbnew.FromMM(y)))
        if rot:
            fp.SetOrientationDegrees(rot)
        for padnum, netname in padnets.items():
            pad = fp.FindPadByNumber(padnum)
            if pad is None:
                raise RuntimeError("%s has no pad %s" % (ref, padnum))
            pad.SetNet(net(netname))
        fp.Value().SetVisible(False)
        ref_fld = fp.Reference()
        ref_fld.SetTextSize(pcbnew.VECTOR2I(pcbnew.FromMM(0.9), pcbnew.FromMM(0.9)))
        ref_fld.SetTextThickness(pcbnew.FromMM(0.15))
        board.Add(fp)

    # Board outline
    for (x1, y1, x2, y2) in [(0, 0, BOARD_W, 0), (BOARD_W, 0, BOARD_W, BOARD_H),
                             (BOARD_W, BOARD_H, 0, BOARD_H), (0, BOARD_H, 0, 0)]:
        seg = pcbnew.PCB_SHAPE(board)
        seg.SetShape(pcbnew.SHAPE_T_SEGMENT)
        seg.SetStart(pcbnew.VECTOR2I(pcbnew.FromMM(x1), pcbnew.FromMM(y1)))
        seg.SetEnd(pcbnew.VECTOR2I(pcbnew.FromMM(x2), pcbnew.FromMM(y2)))
        seg.SetLayer(pcbnew.Edge_Cuts)
        seg.SetWidth(pcbnew.FromMM(0.15))
        board.Add(seg)

    # Silkscreen labels for the DevKit socket, so orientation is unmistakable
    for i, label in enumerate(J1_LABELS):
        t = pcbnew.PCB_TEXT(board)
        t.SetText(label)
        t.SetPosition(pcbnew.VECTOR2I(pcbnew.FromMM(DEV_X + 3.6),
                                      pcbnew.FromMM(DEV_Y + i * PITCH)))
        t.SetLayer(pcbnew.F_SilkS)
        t.SetTextSize(pcbnew.VECTOR2I(pcbnew.FromMM(0.8), pcbnew.FromMM(0.8)))
        t.SetTextThickness(pcbnew.FromMM(0.12))
        board.Add(t)

    add_silkscreen(board)

    for i, label in enumerate(J3_LABELS):
        t = pcbnew.PCB_TEXT(board)
        t.SetText(label)
        t.SetPosition(pcbnew.VECTOR2I(pcbnew.FromMM(DEV_X + 29.6),
                                      pcbnew.FromMM(DEV_Y + i * PITCH)))
        t.SetLayer(pcbnew.F_SilkS)
        t.SetTextSize(pcbnew.VECTOR2I(pcbnew.FromMM(0.8), pcbnew.FromMM(0.8)))
        t.SetTextThickness(pcbnew.FromMM(0.12))
        board.Add(t)

    for text, x, y, size in [("USB end", DEV_X + 8.0, 5.0, 1.0),
                             ("~ = do not use", 42.0, 5.0, 0.9)]:
        t = pcbnew.PCB_TEXT(board)
        t.SetText(text)
        t.SetPosition(pcbnew.VECTOR2I(pcbnew.FromMM(x), pcbnew.FromMM(y)))
        t.SetLayer(pcbnew.F_SilkS)
        t.SetTextSize(pcbnew.VECTOR2I(pcbnew.FromMM(size), pcbnew.FromMM(size)))
        t.SetTextThickness(pcbnew.FromMM(0.2))
        board.Add(t)

    bad = check_overlaps(board)
    if bad:
        print("OVERLAPS:", len(bad))
        for a, b in bad[:25]:
            print("   ", a, "<->", b)
    bds = board.GetDesignSettings()
    bds.m_MinClearance = pcbnew.FromMM(0.13)
    bds.m_CopperEdgeClearance = pcbnew.FromMM(0.3)
    bds.m_HoleClearance = pcbnew.FromMM(0.2)
    board.Save(OUT)
    print("wrote", OUT)
    print("parts", len(PARTS), "nets", len(nets))


if __name__ == "__main__":
    main()
