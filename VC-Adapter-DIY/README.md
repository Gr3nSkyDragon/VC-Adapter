# VC-Adapter-DIY

**PCB v1.0: fabricated, assembled and working** with firmware 2.1-aio (December 2026). 2 layers, 39.8 x 30.9 mm, all through-hole.

A KiCad 10 project for the VC-Adapter: a Seeed XIAO ESP32-S3 plugged straight into a GBA, GBC or Game Boy's link port, with no
GB-Link (Pico) and no PC. It runs firmware **2.1-aio** (was 2.0 and 1.9), the standalone board line of `../firmware/esp32-uds-bridge`
(`esp32-uds-bridge-2.1-aio-esp32s3.bin`): with a Game Boy cartridge it clocks the cartridge itself and trades with a 3DS's Virtual
Console Pokemon games over the 3DS's local wireless; with a GBA game it trades with a Switch's FireRed and LeafGreen, being the
GBA Wireless Adapter for FireRed, LeafGreen and Emerald and the link cable partner for Ruby and Sapphire. (Firmware 1.9 had the
Game Boy side only.)

## Circuit

| Part | What |
| --- | --- |
| U1 | Seeed XIAO ESP32-S3 (DIP) |
| U2 | SparkFun BOB-12009 bidirectional level shifter (BSS138; clones work) |
| J1 | GBA link port plug (`gba_linkport/gba_linkport.pretty/GBALinkPort_Male`), going straight into the console |
| R1, R2 | 10 kOhm each: the console sense divider on pin 1 |
| R3 | 1 kOhm: EN to GND |
| R4 | 150 Ohm: D2 and D3 to EN |
| R5 | 2.2 kOhm: pull-up from pin 3 (the console's SI) to pin 1 |
| D1, D2, D3 | Schottky diodes, all three the same, axial, 7.62 mm lead spacing: D1 clamps EN to 3V3, D2 and D3 feed EN from the console's pin 1 and the XIAO's 5V |

The schematic shows the diodes only as "D": use Schottky ones, as on the working board. With a GBA game pin 1 is only 3.3 V, and
D2's drop comes off what reaches EN, so an ordinary silicon diode may leave EN too low. The resistors are small axial ones (DIN0204, 5.08 mm lead spacing).

The link port's signals are 5 V when a GBA runs a Game Boy cartridge (3.3 V for a GBA game) and the ESP32's pins take 3.3 V, so
the shifter's high side runs from the port's own VCC (pin 1) and follows the console; its low side runs from the XIAO's 3V3. The
shifter has its own pull-ups; R5 adds a stronger one on the console's SI. The pinout is the one the firmware expects (`sdkconfig.aio`, the shared VC-Adapter / GB-Link
pinout); SI and SO are the adapter's, as in the GB-Link's notation:

| Plug pin (console's signal) | Shifter | XIAO ESP32-S3 |
| --- | --- | --- |
| 1 (VCC) | HV | - |
| 2 (SO, the console's output) | HV1 / LV1 | D1 = GPIO2, the adapter's SI |
| 3 (SI, the console's input) | HV2 / LV2 | D2 = GPIO3, the adapter's SO |
| 4 (SD) | HV4 / LV4 | D3 = GPIO4 (unused by a Game Boy) |
| 5 (SC, the clock) | HV3 / LV3 | D0 = GPIO1 |
| 6 (GND), plug shield | GND (both sides) | GND |
| - | LV | 3V3 |

A plug that goes into the console has pins 2 and 3 this way round; a socket with a link cable to the console would have them
the other way (the cable crosses SO and SI).

### Console sense and chip enable

Both use the console's pin 1, which is 5 V with a Game Boy game, 3.3 V with a GBA game and 0 V with the console off:

- **Chip enable:** pin 1 (through D2) or the XIAO's 5V (through D3) drives the ESP32's EN through R4. R3 holds EN low when neither
  is there and D1 clamps it to the 3V3 rail. So the board runs while the console is on or USB is plugged in, and is off otherwise.
  Pin 1 only enables the chip, it does not power it: the power is USB-C, or a battery on the XIAO's BAT pads, which the XIAO's own
  charger keeps charged from USB-C.
- **Console sense:** R1 and R2 halve pin 1, so the firmware can tell a Game Boy game (read as high) from a GBA game (low) and
  picks the 3DS or the Switch side by it.

The XIAO's EN and MTCK are pads on its underside, not on its pin headers, so they are **wired by hand**: one wire from the board's
`EN` hole (R3) to the XIAO's EN pad, one from the `MTCK` hole (R2) to its MTCK pad (GPIO39).

## Building one

1. **Order the PCB** from `VC-Adapter-v1.0-gerbers.zip` on the Releases page: the exact files the working boards were made from
   (JLCPCB). Or export them from KiCad 10 yourself.
2. **Flash the XIAO first**, while it is easy to reach. Flashing it once soldered works too, over its USB-C port. Use
   `uds-esp32-setup.exe` with `esp32-uds-bridge-2.1-aio-esp32s3.bin` in the same folder, choose "VC-Adapter board (2.1-aio)", and
   let it store your keys in the same step: the 3DS key for the 3DS side, the Switch keys for the Switch side.
3. **Solder** the BOB-12009 on the top and the XIAO on the bottom, both on pin headers, and the EN and MTCK wires. The XIAO's
   pads are under the shifter, so check the order you solder in before you start.

KiCad's rule check lists the shifter's pads as inside the XIAO's courtyard: the two are stacked on purpose.

## Status

- Breadboard (XIAO ESP32-S3, BOB-12009, a GBA link plug, wired as above): retail Pokemon Red traded with Virtual Console Blue
  on a 3DS through firmware 1.9, with the board on its own and with a PC watching (`uds-gblink-relay --port`).
- PCB v1.0: assembled, running firmware 2.1-aio, and working.

## Licence

MIT (`LICENSE`). `gba_linkport` is MIT from GB-Link-USB-DIY (its own `LICENSE`).
