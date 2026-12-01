# LAN Tester Mini – 3D-printed case

![Case preview](images/preview.png)

Handheld case for the Waveshare **ESP32-C5-Touch-LCD-2.8** with a **W5500** Ethernet module,
the 3.7 V Li-ion cell (803040, 1000 mAh) and the 8 Ω speaker supplied with the board.
Outer size ≈ 85 × 80 × 25.6 mm, 29.3 mm at the raised W5500 bay.

The model is parametric ([CadQuery](https://github.com/CadQuery/cadquery)). Board geometry comes from
the official [Waveshare STEP model](https://github.com/waveshareteam/ESP32-C5-Touch-LCD-2.8/tree/main/hardware/mechanical);
W5500, battery and speaker dimensions were measured on the real parts.

## Parts

| File | Qty | Orientation on the bed | Notes |
| --- | --- | --- | --- |
| `stl/LT_tub.stl` | 1 | floor down | bottom shell, no supports |
| `stl/LT_battery_cover.stl` | 1 | flat | 100 % infill |
| `stl/LT_frame.stl` | 1 | top face down (already flipped) | display frame with snap skirt |
| `stl/LT_bay_cover.stl` | 1 | standing on its end (already rotated) | add a 5 mm brim |
| `stl/LT_button_x3.stl` | 1 (3 buttons) | flange down | 0.16 mm layers, 100 % infill |

`step/LT_assembly.step` contains all parts in their assembled position for viewing or editing in CAD.

### Print settings

- Material: PETG recommended (heat resistance, durable snaps). PLA is fine for test fits.
- 0.2 mm layers (0.16 mm for the frame and the buttons), 3 walls, 20 % infill.
- No supports are needed for any part.
- Elephant foot compensation 0.1 mm for the frame.

## Hardware

| Item | Qty | Where |
| --- | --- | --- |
| Heat-set insert M2.5 × 3 × 3.5 | 2 | W5500 bosses in the tub |
| Heat-set insert M3 × 5 × 4.2 | 2 | bosses in the bay cover |
| Screw M2.5 × 10 | 4 | board mounting, from below |
| Screw M2.5 × 6 | 2 | W5500 module |
| Screw M3 × 10 | 2 | bay cover, from below |
| Double-sided foam tape | – | battery, speaker |

## Assembly

1. **Inserts** – melt the M2.5 inserts into the two W5500 bosses in the tub and the M3 inserts into the
   two bosses of the bay cover (flush with the boss ends).
2. **Buttons** – place the three plungers into their pockets from the inside, knob outwards
   (order from the USB side: BAT_PWR, RST, BOOT).
3. **Battery** – put the cell between the corner guides, cable towards the BAT connector side.
   Lay the battery cover over it; it rests on the shoulders of the four posts and is held in place by them.
4. **Cables** – connect battery, speaker, UART and 12-pin cables. Route them in the 3 mm space under the
   board; spare Dupont leads go behind the W5500 module.
5. **Board** – set the C5 board onto the posts (glass up) and fix it with 4 × M2.5 × 10 from below.
   The post holes have play, so align the board against the buttons before tightening.
6. **W5500** – fix the module with 2 × M2.5 × 6 (RJ45 into the wall opening). Place the speaker flat on
   the module with foam tape.
7. **Frame** – push the strip on the W5500 side under the bay step, then press the frame down until all
   five snaps click. Its inner stop at the W5500 side keeps the board from sliding during assembly.
8. **Bay cover** – lower it over the W5500 bay so it overlaps the frame strip, press the RJ45 end until the
   snap clicks, then tighten 2 × M3 × 10 from below.

To open the case, remove the two M3 screws and the bay cover, then release the frame snaps by pushing the
bumps in through the windows with a small flat screwdriver.

## Regenerating the files

```text
pip install cadquery
cd hardware/case/src
python3 lan_tester_case.py
```

STL files are written to `../stl`, the assembly to `../step`. All dimensions are constants at the top of
`lan_tester_case.py` (for example `BOARD_SCREW_L`, `HOLE_M25`, snap sizes). The logo text is stored in
`lan_tester_case_texts.csv`.
