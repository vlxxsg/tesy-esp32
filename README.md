# tesy-esp32

Open-source Wi-Fi module firmware for **TESY BelliSlimo** water heaters, running on a cheap **ESP32-C3**.

- Gives a BelliSlimo local Wi-Fi control, including the EC model, which has no Wi-Fi from the factory.
  It also replaces a broken original module.
- **No cloud.** It speaks the same local HTTP API as the original TESY module, so the existing Home
  Assistant **Tesy** integration works unchanged.
- Shows the **water temperature in both tanks**. The heater measures it, but the original module never
  showed it.
- Install from the browser, set up Wi-Fi from your phone.

Tested on two BelliSlimo models (see [Compatibility](#compatibility)).

> **Safety.** The heater contains **230 V**. **Unplug the heater from the mains before you open it** and
> keep it unplugged while you work on it. Opening the heater may void its warranty. You do all of this at
> your own risk. This project is **not affiliated with TESY**.

## What you need
- An **ESP32-C3-Zero** board (Waveshare or compatible, about $5).
- 4 thin insulated wires, a soldering iron, heat-shrink or tape.
- A **multimeter**, for one 5 V check.
- A USB-C cable and a computer with **Chrome or Edge**, for the first install.

## Wiring
The heater's power board has a 4-pin socket printed **"Wi Fi"**.
**Pin 1 is the end nearest the "Wi Fi" print.**

| socket pin | signal | ESP32-C3-Zero pad |
|---|---|---|
| 1 | GND | `GND` |
| 2 | +5 V | `5V` |
| 3 | SDA | `6` (GPIO6) |
| 4 | SCL | `7` (GPIO7) |

![Wiring diagram](docs/img/wiring.svg)

**Measure +5 V between pins 2 (+) and 1 (-) first.** No resistors are needed. Step-by-step guide with
the checks: [docs/hardware.md](docs/hardware.md).

> **Never connect USB while the board is wired to the heater.** Unplug it from the heater first, then
> connect USB. Two 5 V supplies at once can damage the board, the heater or your computer.

## Install
1. Connect the ESP32-C3 to the computer by USB (**not** wired to the heater).
2. Open the **[web installer](https://vlxxsg.github.io/tesy-esp32/)** in Chrome or Edge and press
   **Install**.

Without the web installer, download `tesy-esp32-<version>.factory.bin` from the
[latest release](https://github.com/vlxxsg/tesy-esp32/releases/latest) and run:

```
pip install esptool
esptool --chip esp32c3 erase-flash
esptool --chip esp32c3 write-flash 0x0 tesy-esp32-<version>.factory.bin
```

`erase-flash` clears old settings, like the web installer does. Skip it to keep the Wi-Fi settings of a
board that already runs tesy-esp32.

To build from source, use [PlatformIO](https://platformio.org/): `pio run -e esp32c3 -t upload`.

## First setup
1. Wire the board to the heater (heater unplugged), close the heater, plug it in.
2. On your phone, join the Wi-Fi network **`tesy-esp32-XXXX`** (password **`tesyesp32`**).
   - XXXX is the end of the board's MAC address.
   - The setup page opens by itself. If it doesn't, open `http://192.168.4.1`.
3. Pick your home network (2.4 GHz), enter its password, and tap **Connect**.
4. The setup page shows the IP address it got. Reserve that address in your router, so it stays the same.
   Later, `http://<device-ip>/` shows the Wi-Fi status; the diagnostics are at `http://<device-ip>/diag`.

The setup network turns off once the module is on your Wi-Fi. It comes back by itself when the home
network is gone for more than a minute. It also comes back for 10 minutes after a factory reset on the
heater's panel.

### Status LED
| colour | meaning |
|---|---|
| white | starting / connecting |
| blue | connected to your home Wi-Fi |
| yellow | setup network `tesy-esp32-XXXX` is on |

| pattern | meaning |
|---|---|
| steady | controlling the heater, the heater answers |
| slow blink | listening only (not controlling) |
| double flash | the heater's controller does not answer: check the wiring |

## Home Assistant
Install the **Tesy** integration from HACS
([krasnoukhov/homeassistant-tesy](https://github.com/krasnoukhov/homeassistant-tesy)) and add the heater
by its IP address. For the tank temperatures, add a small REST sensor. Both are described in
[docs/home-assistant.md](docs/home-assistant.md).

## Compatibility
| model | controller id | controller firmware (`hsw`) | power board | max showers | status |
|---|---|---|---|---|---|
| BelliSlimo with Wi-Fi (original module replaced) | 2002 | 200217 | Double tank PWR Rev 2.3 | 4 | tested |
| BelliSlimo EC (no Wi-Fi from the factory) | 2002 | 200216 | Double tank PWR Rev 1.7 | 2 | tested |

On any other controller id the firmware starts **read-only**: it shows the data but changes no settings
on the heater, and the API's set requests return `"api":"Error"`. The diagnostics page (`/diag`) explains this and has a
button to allow writes at your own risk.

**Other models: please [open an issue](https://github.com/vlxxsg/tesy-esp32/issues)** with the model
name, the controller id from the diagnostics page, and whether it worked.

## Updates
- **Over Wi-Fi (keeps the settings):** download `tesy-esp32-<version>.ota.bin` from the releases and send
  it with `espota.py` (password `tesyesp32`), or from source with
  `pio run -e ota -t upload --upload-port <device-ip>`.
- **Web installer:** a new install **erases the settings** (and the energy counters), so you set up Wi-Fi
  again afterwards.

### Replacing an original TESY module
The energy counters start at zero. To keep the heater's total energy in Home Assistant, read `pwc_t` from
the original module first (`http://<old-module-ip>/api?name=pwc_t`, e.g. `"1234567;234567"`). After the
switch, connect to the new module's console (`telnet <device-ip>`) and type `pwc 1234567 234567`.

## Security
- The default password `tesyesp32` is public, and the local API, web pages and console (telnet, port
  23) have no login, like the original module's local API.
- Keep the module on a trusted home network. Don't forward its ports to the internet.
- To use your own password, build with `-DTESY_PASSWORD=\"...\"`. The web pages have no setting for it.

## Troubleshooting
- **The phone doesn't see `tesy-esp32-XXXX`.**
  - Wait a minute after power-on.
  - Check that Wi-Fi is on at the heater's panel (BOOST + Vacation held for 10 s in standby). That switch
    turns the socket's 5 V on and off.
  - If the LED is off, there is no power: check the wiring and measure the 5 V.
- **Double-flashing LED.** The heater's controller doesn't answer. Check SDA/SCL (pins 3 and 4) and GND.
- **It won't join my Wi-Fi.** Only 2.4 GHz networks work. The setup page says why it failed (wrong password, network
  not heard); the diagnostics page shows the last Wi-Fi error and the signal level of your network.
- **Writes are blocked.** The diagnostics page row "Writes to the controller" says why:
  - "untested controller": your controller is not on the tested list, see [Compatibility](#compatibility);
  - "read-only": the **Test** button was used. It stays read-only across restarts until you press **Run**.
- **The heater isn't controlled after a restart.** The **Stop** button turns off "Take control at boot".
  Press **Run** to turn it back on.

## Local API
The same as the original module:
- `GET /api?name=_all` returns all fields as JSON.
- `GET /api?name=<field>&set=<value>` changes a field.

| field | meaning | writable |
|---|---|---|
| `pwr` | 1 = on, 0 = standby | yes |
| `mode` | 0 manual, 1-3 programs P1-P3, 4 eco, 5 eco comfort, 6 eco night | yes |
| `tmpT` | target showers (0..`tmpMX`) | yes |
| `bst`, `lck`, `vac` | boost, child lock, vacation (0/1) | yes |
| `prgP1MO` ... `prgP3SU` | weekly programs, 24 hex bytes per day | yes |
| `prgVac` | vacation settings (6 hex bytes) | yes |
| `tz` | POSIX time zone, default CET/CEST | yes |
| `tmpC`, `tmpR`, `tmpMX` | available showers, effective target, maximum | no |
| `ht`, `cdt` | heating demand, minutes until ready | no |
| `pwc_t` | running time of the two heating elements in seconds, `"element 1;element 2"` (energy) | console `pwc` |
| `pwc_u` | the same since the last reset: `{"date", "timestamp", "utc": "a;b"}` | `set=0` resets |
| `tankL`, `tankR` | left / right tank temperature, degC (`""` if the sensor is unplugged) | no |
| `tankLtop`, `tankLaux`, `tankRtop`, `tankRaux` | extra tank values, see [PROTOCOL.md](docs/PROTOCOL.md#tank-temperatures) | no |
| `id`, `hsw`, `wsw` | controller id, controller firmware, this firmware's version | no |
| `PICTime`, `date`, `wtstp` | heater clock, module time, Unix time | no |
| `wIP`, `wSSID`, `wdBm`, `MAC`, `wup` | network info and uptime | no |

The heater protocol (I2C registers) is documented in [docs/PROTOCOL.md](docs/PROTOCOL.md).

## Support
If this saved you a new Wi-Fi module or made your heater smarter, you can
[buy me a coffee via GitHub Sponsors](https://github.com/sponsors/vlxxsg). Bug reports and captures from
other models help just as much.

## License
[MIT](LICENSE). TESY and BelliSlimo are trademarks of their owner. This project is not affiliated with or
endorsed by TESY.
