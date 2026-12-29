# Home Assistant

tesy-esp32 serves the same local HTTP API as the original TESY Wi-Fi module, so it works with the
existing **Tesy** custom integration
([krasnoukhov/homeassistant-tesy](https://github.com/krasnoukhov/homeassistant-tesy)). Nothing in Home
Assistant needs to know that the module is not the original one.

## 1. Install the integration (HACS)
1. In HACS, search for **Tesy**, open it and choose **Download**.
2. Restart Home Assistant.

## 2. Add the heater
1. **Settings > Devices & services > Add integration > Tesy**.
2. Fill in:
   - **IP address:** the address shown on the module's Wi-Fi setup page, or in your router's list of
     clients (`tesy-esp32-XXXX`). Reserve it in your router (DHCP reservation), so it never changes.
   - **Power of the heater for energy calculation:** the power in watts from the heater's rating label
     (for example `2000`). For BelliSlimo the integration actually takes the two element powers reported
     by the heater, so this value doesn't change the energy sensors.
   - **Use old API for devices with Atheros chip:** off.
3. You get a water heater entity (power, modes, target showers) plus the integration's other sensors and
   switches. See the integration's README for the full list.

## 3. Tank temperatures (optional)
The heater's controller measures the water temperature in both tanks, but the original module never
exposed it. tesy-esp32 adds it to the API (`tankL`, `tankR`, plus `tankLtop`, `tankLaux`, `tankRtop`,
`tankRaux`; see [PROTOCOL.md](PROTOCOL.md#tank-temperatures)). The Tesy integration doesn't read
these fields yet, so add them with a REST sensor.

Create `config/packages/tesy_esp32.yaml` (packages need `homeassistant: packages: !include_dir_named
packages` in `configuration.yaml`), or paste the `rest:` block into `configuration.yaml`:

```yaml
# TESY BelliSlimo tank temperatures from tesy-esp32
rest:
  - resource: http://<device-ip>/api?name=_all
    scan_interval: 30
    timeout: 10
    sensor:
      - name: "Boiler left tank"
        unique_id: tesy_esp32_tank_left
        icon: mdi:water-boiler
        device_class: temperature
        state_class: measurement
        unit_of_measurement: "°C"
        value_template: "{{ value_json.tankL | float(none) }}"
        json_attributes:
          - tankLtop
          - tankLaux
      - name: "Boiler right tank"
        unique_id: tesy_esp32_tank_right
        icon: mdi:water-boiler
        device_class: temperature
        state_class: measurement
        unit_of_measurement: "°C"
        value_template: "{{ value_json.tankR | float(none) }}"
        json_attributes:
          - tankRtop
          - tankRaux
```

Replace `<device-ip>` with the module's IP, then check the configuration and restart Home Assistant (or
reload "RESTful" from **Developer tools > YAML**). You get `sensor.boiler_left_tank` and
`sensor.boiler_right_tank`.

- The **left tank** heats up first and is the hotter one. The **right tank** is on the cold-water inlet
  side, so it drops fastest when you use hot water.
- A tank shows *unknown* if its sensor is unplugged.

A history graph of both sensors next to the Tesy card shows nicely how the heater charges and how a
shower drains it.
