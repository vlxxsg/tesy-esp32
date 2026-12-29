# Hardware: wiring tesy-esp32 into the heater

> **Danger: mains voltage.** The heater's power board carries 230 V. **Unplug the heater from the
> mains** (or switch off its breaker) before you open the cover, and keep it unplugged while you work.
> Opening the heater may void its warranty. You do this at your own risk.

## What you need
- **ESP32-C3-Zero** (Waveshare, or a compatible board with the same pad labels). Its pad labels are
  GPIO numbers: `6` is GPIO6, `7` is GPIO7. Its on-board RGB LED is used as the status light.
- 4 thin insulated wires (about 15-20 cm), or a 4-pin cable that fits the heater's socket.
- Soldering iron, heat-shrink tube or tape.
- **A multimeter**, needed for one check before connecting.
- A USB-C cable and a computer with Chrome or Edge for the first install.

No resistors are needed: the ESP32-C3's internal pull-ups are enough on this bus.

## The socket
On the heater's power board there is a 4-pin socket printed **"Wi Fi"**. On heaters with Wi-Fi from the
factory, the original TESY module's cable plugs in here. On the EC model without Wi-Fi, the socket is
there and powered, just empty.

| socket pin | signal | ESP32-C3-Zero pad | suggested wire colour |
|---|---|---|---|
| **1** (the end nearest the "Wi Fi" print) | GND | `GND` | black |
| 2 | +5 V | `5V` | red |
| 3 | SDA | `6` | blue |
| 4 | SCL | `7` | yellow |

![Wiring diagram](img/wiring.svg)

This pinout was checked on two boards ("Double tank PWR" Rev 2.3 and Rev 1.7). Other boards may
differ, so measure first.

## Measure first (1 minute, avoids a dead board)
1. With the heater still unplugged, plug the original module's cable out (if there is one).
2. Set the multimeter to DC volts, put the probes on **pin 2 (+) and pin 1 (-)**, and only then plug the
   heater in. You should read about **+5 V**.

   > **The opened heater is live at 230 V during this step.** Touch nothing but the two socket pins, use
   > probes with insulated tips, keep your other hand away from the board, and keep children and pets
   > away. If you are not comfortable working near mains voltage, skip this step and ask someone who is.

   - If you read -5 V, the pin order is reversed on your board (pin 1 is +5 V): swap the GND and 5V wires.
   - If you read nothing, check that the heater is on (or in standby) and that Wi-Fi is switched on at the
     panel: hold BOOST + Vacation for 10 s in standby. That switch turns the socket power on and off.
3. **Unplug the heater again** before you connect anything.

## Install order
1. **Install the firmware first**, with the board on USB and **not** wired to the heater:
   [web installer](https://vlxxsg.github.io/tesy-esp32/).
2. Unplug USB. **Never connect USB while the board is wired to the heater**: two 5 V supplies fighting each
   other can damage the board, the heater's controller or your computer.
3. With the heater unplugged, solder or crimp the 4 wires as in the table and plug them into the socket.
4. Insulate the board (heat-shrink or tape) so nothing can touch the power board, and secure it with
   cable ties away from hot parts and the 230 V terminals.
5. Close the cover and plug the heater in. The LED lights white, then yellow (setup access point) or blue
   (home Wi-Fi). See the [README](../README.md#first-setup).

## Status LED
| colour | meaning |
|---|---|
| white | starting / connecting |
| blue | connected to your home Wi-Fi |
| yellow | its own setup access point is on (`tesy-esp32-XXXX`) |

| pattern | meaning |
|---|---|
| steady | controlling the heater, the controller answers |
| slow blink | listening only (not controlling) |
| double flash | controlling, but the heater's controller does not answer: check the wiring |

The colours were chosen so they look the same on boards with RGB or GRB LEDs.
