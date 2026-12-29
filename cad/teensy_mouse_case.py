"""Parametric 3D-printable enclosure for dual Teensy 4.1 on 50x70 mm perfboard.

Designed for FDM 3D printing (no supports required):
- Two-piece split-line enclosure (bottom tray + stepped-lip top lid)
- 4x M2.5 corner screws (self-tapping or heat-set inserts)
- Split-line cable exits so soldered host cables drop in without desoldering:
  * South wall: 2x micro-USB port cutouts (aligned to both Teensy 4.1 boards)
  * North wall: centered dual-cable exit + internal strain-relief tie-down
  * East wall (SE corner): side cable exit notch for auxiliary cable
- Top lid: LED viewing windows, Program button access holes, and MCU vent slots
"""

from __future__ import annotations

from pathlib import Path

from build123d import (
    Align,
    Axis,
    Box,
    Cylinder,
    Location,
    Part,
    chamfer,
    export_step,
    export_stl,
    fillet,
)
from cad_studio.exporter import PartSpec, SceneAssembly

# =============================================================================
# Parametric Dimensions (mm)
# =============================================================================
# Perfboard (standard 5x7 cm green FR-4)
PCB_W = 50.0
PCB_L = 70.0
PCB_T = 1.6

# Teensy 4.1 (2x mounted side-by-side)
TEENSY_W = 17.78
TEENSY_L = 60.96
TEENSY_T = 1.6
TEENSY_OFFSET_X = 11.43  # +/- 4.5 * 2.54 mm -> 5.08 mm center cable channel
TEENSY_OFFSET_Y = -1.52  # Micro-USB flush with south edge of perfboard
TEENSY_STANDOFF_Z = 3.2  # Pin header height above perfboard

# Enclosure clearances & walls
CLEARANCE_XY = 0.6
WALL = 2.4
FLOOR_T = 2.2
LID_T = 2.4
UNDER_PCB_Z = 5.5        # Solder pin, underside wire & SE corner cable clearance
ABOVE_PCB_Z = 15.0       # Teensy + headers + top-routed host cables

# Derived internal & external dimensions
INNER_W = PCB_W + 2 * CLEARANCE_XY          # 51.2 mm
INNER_L = PCB_L + 2 * CLEARANCE_XY          # 71.2 mm
OUTER_W = INNER_W + 2 * WALL + 6.0          # 62.0 mm (extra width for corner bosses)
OUTER_L = INNER_L + 2 * WALL + 6.0          # 82.0 mm (extra length for corner bosses)
CAVITY_H = UNDER_PCB_Z + PCB_T + ABOVE_PCB_Z  # 20.6 mm
BASE_H = FLOOR_T + CAVITY_H - 3.0           # 19.8 mm (parting line near top of cavity)
LID_SKIRT_H = 3.0                           # Lid drops down 3 mm to meet parting line
TOTAL_H = BASE_H + LID_SKIRT_H + LID_T      # 25.2 mm

# Corner M2.5 screw bosses
BOSS_X = OUTER_W / 2 - 4.2                  # 26.8 mm
BOSS_Y = OUTER_L / 2 - 4.2                  # 36.8 mm
BOSS_OD = 6.2
SCREW_PILOT_D = 2.2                         # M2.5 self-tapping (or 3.5 mm for insert)
SCREW_CLEAR_D = 2.8
SCREW_HEAD_D = 5.2
SCREW_HEAD_H = 2.0

# Cutouts (all open to parting line for drop-in cable assembly)
USB_CUT_W = 13.5
USB_CUT_H = 9.5
NORTH_CABLE_W = 12.0
NORTH_CABLE_H = 8.0
EAST_CABLE_W = 10.0
EAST_CABLE_Y = -29.5     # Right at SE corner where cable anchors under board
EAST_CABLE_Z_MIN = FLOOR_T + 0.5  # Low clearance right down to floor level


def _make_perfboard() -> Part:
    """Reference 50x70 mm perfboard."""
    pcb = Box(PCB_W, PCB_L, PCB_T, align=(Align.CENTER, Align.CENTER, Align.MIN))
    pcb = pcb.move(Location((0, 0, FLOOR_T + UNDER_PCB_Z)))
    # 4 corner mounting holes
    for sx in (-1, 1):
        for sy in (-1, 1):
            hole = Cylinder(1.1, PCB_T + 1.0, align=(Align.CENTER, Align.CENTER, Align.CENTER))
            pcb -= hole.move(Location((sx * (PCB_W / 2 - 2.5), sy * (PCB_L / 2 - 2.5), FLOOR_T + UNDER_PCB_Z + PCB_T / 2)))
    return pcb


def _make_teensy_board(x_center: float) -> Part:
    """Reference Teensy 4.1 board with micro-USB, microSD, MCU, and Program button."""
    z0 = FLOOR_T + UNDER_PCB_Z + PCB_T + TEENSY_STANDOFF_Z
    board = Box(TEENSY_W, TEENSY_L, TEENSY_T, align=(Align.CENTER, Align.CENTER, Align.MIN))
    board = board.move(Location((x_center, TEENSY_OFFSET_Y, z0)))

    # Micro-USB receptacle at south end
    usb = Box(7.8, 5.8, 2.8, align=(Align.CENTER, Align.CENTER, Align.MIN))
    usb = usb.move(Location((x_center, TEENSY_OFFSET_Y - TEENSY_L / 2 + 2.0, z0 + TEENSY_T)))

    # MicroSD card slot at north end
    sd = Box(14.0, 15.0, 1.9, align=(Align.CENTER, Align.CENTER, Align.MIN))
    sd = sd.move(Location((x_center, TEENSY_OFFSET_Y + TEENSY_L / 2 - 8.0, z0 + TEENSY_T)))

    # MIMXRT1062 MCU
    mcu = Box(10.0, 10.0, 1.5, align=(Align.CENTER, Align.CENTER, Align.MIN))
    mcu = mcu.move(Location((x_center, TEENSY_OFFSET_Y + 2.0, z0 + TEENSY_T)))

    # Program pushbutton
    btn = Box(3.5, 3.5, 2.2, align=(Align.CENTER, Align.CENTER, Align.MIN))
    btn = btn.move(Location((x_center, TEENSY_OFFSET_Y + 18.0, z0 + TEENSY_T)))

    return board + usb + sd + mcu + btn


def _make_bottom_tray() -> Part:
    """3D-printable bottom enclosure tray."""
    # Outer shell
    outer = Box(OUTER_W, OUTER_L, BASE_H, align=(Align.CENTER, Align.CENTER, Align.MIN))
    outer = fillet(outer.edges().filter_by(Axis.Z), radius=3.5)

    # Main inner cavity
    cavity = Box(INNER_W, INNER_L, BASE_H - FLOOR_T + 1.0, align=(Align.CENTER, Align.CENTER, Align.MIN))
    cavity = cavity.move(Location((0, 0, FLOOR_T)))
    tray = outer - cavity

    # 4 internal PCB support ledges (under perfboard corners; SE ledge shifted north to clear low SE cable)
    for sx in (-1, 1):
        for sy in (-1, 1):
            ledge = Box(5.5, 5.5, UNDER_PCB_Z, align=(Align.CENTER, Align.CENTER, Align.MIN))
            lx = sx * (INNER_W / 2 - 2.75)
            ly = sy * (INNER_L / 2 - 2.75)
            if sx == 1 and sy == -1:
                # Shift SE support ledge slightly north so the low SE cable channel is completely unobstructed
                ly = -INNER_L / 2 + 12.5
            tray += ledge.move(Location((lx, ly, FLOOR_T)))

    # Center PCB support rib (prevents board flex when plugging in micro-USB)
    rib = Box(4.0, 26.0, UNDER_PCB_Z, align=(Align.CENTER, Align.CENTER, Align.MIN))
    tray += rib.move(Location((0, -10.0, FLOOR_T)))

    # Internal strain-relief post near North cable exit
    tie_post = Box(16.0, 3.0, 3.5, align=(Align.CENTER, Align.CENTER, Align.MIN))
    tray += tie_post.move(Location((0, INNER_L / 2 - 5.5, FLOOR_T)))

    # 4 corner M2.5 screw bosses
    for sx in (-1, 1):
        for sy in (-1, 1):
            bx, by = sx * BOSS_X, sy * BOSS_Y
            boss = Cylinder(BOSS_OD / 2, BASE_H - FLOOR_T, align=(Align.CENTER, Align.CENTER, Align.MIN))
            tray += boss.move(Location((bx, by, FLOOR_T)))

    # Cutout: 2x South micro-USB ports (open to top parting line)
    usb_z_min = FLOOR_T + UNDER_PCB_Z + PCB_T + TEENSY_STANDOFF_Z - 1.5
    for sx in (-1, 1):
        cut = Box(USB_CUT_W, WALL + 8.0, BASE_H - usb_z_min + 2.0, align=(Align.CENTER, Align.CENTER, Align.MIN))
        tray -= cut.move(Location((sx * TEENSY_OFFSET_X, -OUTER_L / 2 + 2.0, usb_z_min)))

    # Cutout: North dual host-cable exit (open to top parting line)
    north_z_min = BASE_H - NORTH_CABLE_H
    north_cut = Box(NORTH_CABLE_W, WALL + 8.0, NORTH_CABLE_H + 2.0, align=(Align.CENTER, Align.CENTER, Align.MIN))
    tray -= north_cut.move(Location((0, OUTER_L / 2 - 2.0, north_z_min)))

    # Cutout: East SE-corner auxiliary cable exit (low down to floor, open to top parting line for drop-in)
    east_cut_h = BASE_H - EAST_CABLE_Z_MIN + 2.0
    east_cut = Box(WALL + 8.0, EAST_CABLE_W, east_cut_h, align=(Align.CENTER, Align.CENTER, Align.MIN))
    tray -= east_cut.move(Location((OUTER_W / 2 - 2.0, EAST_CABLE_Y, EAST_CABLE_Z_MIN)))

    # Drill M2.5 pilot holes in the 4 corner bosses
    for sx in (-1, 1):
        for sy in (-1, 1):
            bx, by = sx * BOSS_X, sy * BOSS_Y
            pilot = Cylinder(SCREW_PILOT_D / 2, BASE_H - 3.0, align=(Align.CENTER, Align.CENTER, Align.MIN))
            tray -= pilot.move(Location((bx, by, 3.5)))

    return tray


def _make_top_lid() -> Part:
    """3D-printable top lid with stepped alignment lip, LED windows, button holes, and vents."""
    z_base = BASE_H

    # Outer lid cap + skirt
    lid = Box(OUTER_W, OUTER_L, LID_SKIRT_H + LID_T, align=(Align.CENTER, Align.CENTER, Align.MIN))
    lid = fillet(lid.edges().filter_by(Axis.Z), radius=3.5)
    lid = lid.move(Location((0, 0, z_base)))

    # Hollow out underside of skirt (leaving 1.5 mm stepped alignment lip)
    skirt_cav = Box(INNER_W + 0.6, INNER_L + 0.6, LID_SKIRT_H + 0.5, align=(Align.CENTER, Align.CENTER, Align.MIN))
    lid -= skirt_cav.move(Location((0, 0, z_base - 0.5)))

    # 4 corner M2.5 clearance + countersink holes
    for sx in (-1, 1):
        for sy in (-1, 1):
            bx, by = sx * BOSS_X, sy * BOSS_Y
            clr = Cylinder(SCREW_CLEAR_D / 2, LID_SKIRT_H + LID_T + 2.0, align=(Align.CENTER, Align.CENTER, Align.MIN))
            lid -= clr.move(Location((bx, by, z_base - 1.0)))
            csink = Cylinder(SCREW_HEAD_D / 2, SCREW_HEAD_H + 0.5, align=(Align.CENTER, Align.CENTER, Align.MIN))
            lid -= csink.move(Location((bx, by, z_base + LID_SKIRT_H + LID_T - SCREW_HEAD_H)))

    # 2x Program button access holes (over white tactile buttons)
    for sx in (-1, 1):
        btn_hole = Cylinder(2.25, LID_T + 4.0, align=(Align.CENTER, Align.CENTER, Align.MIN))
        lid -= btn_hole.move(Location((sx * TEENSY_OFFSET_X, TEENSY_OFFSET_Y + 18.0, z_base + LID_SKIRT_H - 1.0)))

    # 2x LED viewing windows (over orange Teensy status LEDs)
    for sx in (-1, 1):
        led_win = Box(4.0, 4.0, LID_T + 4.0, align=(Align.CENTER, Align.CENTER, Align.MIN))
        lid -= led_win.move(Location((sx * TEENSY_OFFSET_X, TEENSY_OFFSET_Y + 13.0, z_base + LID_SKIRT_H - 1.0)))

    # MCU ventilation slots (3 slots over each Teensy MCU region)
    for sx in (-1, 1):
        for i in range(-1, 2):
            slot = Box(11.0, 2.0, LID_T + 4.0, align=(Align.CENTER, Align.CENTER, Align.MIN))
            lid -= slot.move(Location((sx * TEENSY_OFFSET_X, TEENSY_OFFSET_Y + i * 4.5, z_base + LID_SKIRT_H - 1.0)))

    return lid


def build_assembly() -> SceneAssembly:
    """Build the full CAD Studio scene assembly and export 3D-printable STL/STEP files."""
    bottom = _make_bottom_tray()
    lid = _make_top_lid()
    pcb = _make_perfboard()
    teensy_left = _make_teensy_board(-TEENSY_OFFSET_X)
    teensy_right = _make_teensy_board(TEENSY_OFFSET_X)

    # Export 3D-printable files next to this script
    out_dir = Path(__file__).resolve().parent / "exports"
    out_dir.mkdir(parents=True, exist_ok=True)
    export_stl(bottom, str(out_dir / "teensy_mouse_case_bottom.stl"))
    export_stl(lid, str(out_dir / "teensy_mouse_case_top.stl"))
    export_step(bottom, str(out_dir / "teensy_mouse_case_bottom.step"))
    export_step(lid, str(out_dir / "teensy_mouse_case_top.step"))

    return SceneAssembly(
        title="Dual Teensy 4.1 Perfboard Case (3D Printable)",
        description=(
            "Two-piece FDM-printable enclosure for dual Teensy 4.1 on 50x70 mm perfboard. "
            "Includes split-line micro-USB & host cable exits, strain relief, LED windows, "
            "Program button access, and 4x M2.5 corner screws."
        ),
        parts=[
            PartSpec(
                name="Case_Bottom_Tray",
                shape=bottom,
                color="#334155",
                roughness=0.55,
                metallic=0.1,
                explode_dir=(0.0, 0.0, -18.0),
                group="Enclosure",
            ),
            PartSpec(
                name="Case_Top_Lid",
                shape=lid,
                color="#475569",
                roughness=0.55,
                metallic=0.1,
                opacity=0.92,
                explode_dir=(0.0, 0.0, 28.0),
                group="Enclosure",
            ),
            PartSpec(
                name="Perfboard_50x70mm",
                shape=pcb,
                color="#15803d",
                roughness=0.5,
                metallic=0.15,
                explode_dir=(0.0, 0.0, 0.0),
                group="Electronics",
            ),
            PartSpec(
                name="Teensy_4_1_Left",
                shape=teensy_left,
                color="#16a34a",
                roughness=0.45,
                metallic=0.25,
                explode_dir=(0.0, 0.0, 8.0),
                group="Electronics",
            ),
            PartSpec(
                name="Teensy_4_1_Right",
                shape=teensy_right,
                color="#16a34a",
                roughness=0.45,
                metallic=0.25,
                explode_dir=(0.0, 0.0, 8.0),
                group="Electronics",
            ),
        ],
    )


if __name__ == "__main__":
    build_assembly()
