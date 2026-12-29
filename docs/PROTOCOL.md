# TESY BelliSlimo (controller id 2002): Wi-Fi module <-> controller protocol

How the original TESY Wi-Fi module talks to the heater's controller (a PIC microcontroller),
worked out by sniffing the I2C bus of a BelliSlimo with the original module (Netkom board V4.2.4,
module firmware `wsw` 0.29, controller `hsw` 200217) while driving the module's local HTTP API,
and confirmed on a BelliSlimo EC (no Wi-Fi from the factory, `hsw` 200216) with tesy-esp32 as
the only master.

Anything marked "?" is not understood yet. Corrections and captures from other models are welcome.

## Physical layer
- The heater's power board has a 4-pin socket printed "Wi Fi" (board "Double tank PWR", seen as
  Rev 2.3 and Rev 1.7).
- Socket pinout (the same on both boards): **pin 1 = GND (the end nearest the "Wi Fi" print),
  2 = +5 V, 3 = SDA, 4 = SCL.** Measure before wiring, see [hardware.md](hardware.md).
- The socket has 5 V even on the EC model without Wi-Fi.
- I2C: the module is the master, the controller is a slave at 7-bit address **0x05**.
- SCL is about 60 kHz (about 8.4 us half period).
- The ESP32-C3's internal pull-ups are enough on SDA/SCL (0 errors in thousands of transactions).

## Transactions
- **Read a register:** `S 05W reg Sr 05R d0 [d1 ...] NACK P`.
- **Write a single register:** `S 05W reg val Sr 05W reg Sr 05R val' NACK P`.
  - The read-back `val'` is what the controller accepted.
  - Example: boost while the heater is off is refused (03=A0 written, 80 read back).
- **Write a block (0x90..0xA5):** `S 05W reg len d0..d(len-1) Sr 05W reg Sr 05R ... P`.
  - len = 0x06 for 0x90, 0x18 for 0x91..0xA5.
- **Set the clock, in one transaction:**
  `S 05W 00 20 Sr 05W 17 mm hh DD wd MM YY Sr 05W 16 ss Sr 05W 2F Sr 05R x P`.
  - The values are binary, not BCD.
  - wd counts Saturday = 0 (so Tuesday = 3).
  - Register 16 holds the seconds.
  - tesy-esp32 writes local time (from its POSIX TZ setting, default CET/CEST) after an NTP sync,
    then every hour.
- **Polling:** about once per second, the original module reads 2F 00 01 02 1F 03 04 29 2E. It reads
  the 0x90..0xA5 blocks now and then.

## Registers
| reg | API field | meaning |
|---|---|---|
| 00 | reset | bit2 = "reset acknowledged" flag, normally 04. 0x20 is written before a clock write ("clock follows"). |
| 01 | err | error bits, 00 = OK. Left tank sensor open = 0x50, right tank sensor open = 0x05. |
| 02 | tmpT | target showers, 0..tmpMX (R/W) |
| 03 | pwr/mode/bst/lck/vac | control bits, see below (R/W) |
| 04 | ht | bit0 = heat demand (API ht=1), bit1 = element 1 on, bit2 = element 2 on. 03 or 05 = heating, 01 = demand but off, 00 = target reached. See "Heating elements" below |
| 05..0C | tankR, tankRtop, tankRaux, tankLaux | tank temperatures, see below |
| 16..1C | PICTime | sec, min, hour, day, weekday (SA=0), month, year-2000 (binary) |
| 1F | tmpR | effective target showers |
| 29 | tmpC | current showers (hot water available) |
| 2A..2D | tankL, tankLtop | tank temperatures, see below |
| 2E | cdt | minutes until ready (0x28 = 40) |
| 2F | tmpMX | maximum showers (4 on the Wi-Fi model, 2 on the EC model); read back after the clock write |
| 80 | id/hsw | 3 bytes, e.g. 20 02 17 (read-only) |
| 90 | prgVac | 6 bytes, e.g. 03 0C 14 05 0A 10 (vacation; semantics ?) |
| 91..97 | prgP1 | SA SU MO TU WE TH FR, 24 bytes each (one per hour, FF = none, FF-n = n showers) |
| 98..9E | prgP2 | same layout |
| 9F..A5 | prgP3 | same layout |
| A6 | parNF | 32 bytes (read-only, read at start-up) |

### Register 03 (control)
| bits | meaning |
|---|---|
| 7 | 1 = standby/off (pwr=0) |
| 6 | vacation (vac=1 wrote C0) |
| 5 | boost (bst=1, accepted only while on) |
| 4 | child lock (lck) |
| 2..0 | mode: 0 = manual, 1..3 = P1..P3, 4..6 = eco, eco comfort, eco night |

### Tank temperatures
BelliSlimo has two flat tanks with one NTC sensor each. The controller reports three values per sensor,
each 16-bit little endian in 1/256 degC. They were identified with a hot-water draw and by unplugging
each sensor.

| tank | measured | a little higher (corrected/estimate?) | derived (?) |
|---|---|---|---|
| left (the tank with the heating element that gets hot first) | 2A-2B (`tankL`) | 2C-2D (`tankLtop`) | 0B-0C (`tankLaux`) |
| right (cold water inlet side) | 05-06 (`tankR`) | 07-08 (`tankRtop`) | 09-0A (`tankRaux`) |

- An unplugged sensor reads 0x00D6 (0.84) in the first two values and 0 in the derived one. tesy-esp32
  then reports "" for that tank.
- The derived right-tank value fell to about 6-11 degC after a 2-minute hot-water draw, so it may be an
  estimate of the inlet water.

### Heating elements and energy
BelliSlimo has one heating element per tank. On the EC heater (parNF bytes 19-20 = 3C 6E, i.e. 1200 W and
2200 W at x20 W), a power meter in the heater's mains plug showed:
- register 04 = 03 (bit1): ~1160 W, and the right tank warms up. This is element 1 = parNF byte 19.
- the other element draws ~2120 W = parNF byte 20 (element 2, bit2).
- Only these two levels appear in 30 days of readings: the elements never run at the same time.

The original module counts the running time of each element itself (the controller has no such
register) and serves it as `pwc_t` = `"seconds element 1;seconds element 2"` and `pwc_u` =
`{"date","timestamp","utc":"a;b"}` (since the last reset, `name=pwc_u&set=0`), updated hourly.
The Tesy integration multiplies the seconds by the parNF element powers. tesy-esp32 counts the same from
bits 1 and 2 of register 04 and keeps the counters in flash.

## Start-up sequence of the original module (first traffic ~3.8 s after power-on)
1. `80` read 2 bytes, then 3 bytes: `20 02 17` (API id=2002, hsw=200217).
2. One normal poll (2F 00 01 02 1F 03 04 29 2E).
3. `16` read 7 bytes: `ss mm hh DD wd MM YY` (API PICTime).
4. `90` read 6 bytes (prgVac).
5. `A6` read 32 bytes (identical to API parNF).
6. All 21 program blocks.
7. After NTP: the clock-set transaction.

## Panel functions
- **Wi-Fi on/off** is BOOST + Vacation held for 10 s or more in standby.
  - It only switches the 5 V supply of the module socket.
  - The Wi-Fi icon follows the socket power, even with no module plugged in.
  - The module gets no I2C notification; it simply loses power.
- **Factory reset** is On/Off held for 10 s or more in standby, with all symbols lit:
  1. The controller cuts the module power briefly.
  2. On start-up register 00 reads 00 instead of 04 (bit2 = 0: "controller was factory reset", API
     `reset=0`).
  3. The module acknowledges by writing 00=04 (single-register write with read-back).
  4. The original module then opens its pairing access point. tesy-esp32 opens its setup access point
     for 10 minutes instead.
  - The reset changed the mode to 4 (eco). Programs, tmpT and prgVac were kept.
  - Pairing with the TESY app produced no I2C traffic at all: the tank volume and power entered in the
    app live in the module or the cloud, not in the controller.
- **A replacement module must**, on start-up, check 00 bit2. If it is 0, write 00=04.

## Example register dump 00-2F (EC heater)
```
00: 04 00 00 80 00 13 17 87   08: 18 0A 04 8C 27 00 00 00
10: 00 00 00 00 00 00 34 05   18: 0F 0C 03 04 00 96 2B 00
20: 00 00 00 00 00 00 00 00   28: 00 01 5D 4D DA 4F 00 02
```
