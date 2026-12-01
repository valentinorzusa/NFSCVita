# Controls Layout

![NFSCVita PS Vita Controls Layout](../assets/controls_layout.png)

NFSCVita ships with two built-in PS Vita controller layouts (`ug2_layout=on` by default, or `ps2_layout=on` for a classic PlayStation 2 feel), full rear-touchpad pointer & quadrant support, optional front-touchscreen trigger quadrants, and automatic PlayStation Vita button prompts (`button_prompts=vita`).

Any custom remap configured on Carbon's in-game **Controls** screen (which displays readable names like `Triangle`, `L1`, `Rear L2`, `Left Stick X`) is preserved and saved with your profile.

## Driving

| Action | Default Vita Layout (`ug2_layout=on`) | PS2 Classic Layout (`ps2_layout=on`) |
|---|---|---|
| Gas / Throttle | `R` | `Cross` |
| Brake / Reverse | `L` | `Square` |
| Steer | Left Stick | Left Stick |
| Handbrake | `Cross` | `Circle` |
| Nitrous (NOS) | `Circle` | `L` (L1) |
| Speedbreaker | D-Pad Down | `R` (R1) |
| Activate Crew | D-Pad Left | `Triangle` |
| Engage Event / Shop | D-Pad Up | D-Pad Up |
| World Map (Free Roam) | — | D-Pad Left |
| SMS / Messages | — | D-Pad Right |
| Shift Up / Shift Down | `Triangle` / `Square` | Unbound (automatic transmission) |
| Change Camera | Rear Touch Lower-Right (`Rear R3`) | Rear Touch Upper-Left (`Rear L2`) |
| Look Back | Rear Touch Lower-Left (`Rear L3`) | Rear Touch Lower-Left (`Rear L3`) |
| Reset Car | `Select` (short tap) | `Select` (short tap) |
| Pause | `Start` | `Start` |

## Menus & World Map

| Input | Default Vita Layout (`ug2_layout=on`) | PS2 Classic Layout (`ps2_layout=on`) |
|---|---|---|
| D-Pad / Left Stick | Navigate menus | Navigate menus |
| `Cross` | Accept / Select | Accept / Select |
| `Circle` | Back / Cancel | Extra Menu Action (FE Button 5) |
| `Triangle` | Extra Menu Action (FE Button 5) | Back / Cancel |
| `Square` | Extra Menu Action (FE Button 4) | Extra Menu Action (FE Button 4) |
| `Start` | Start / Confirm | Start / Confirm |
| `L` / `R` | Menu Tabs / Zoom World Map / FE 1 & 0 | Primary Menu Tabs (L1/R1) / Zoom World Map |
| Rear Touch Upper-Left (`L2`) / Upper-Right (`R2`) | — | Secondary FE Tabs (FE Button 1 / 0) |
| Right Stick | Move World Map & Menu Cursor | Move World Map & Menu Cursor |
| Rear Touchpad (slide / tap / edge hold) | Direct cursor / Click / Scroll World Map | Direct cursor / Click / Scroll World Map |

## Touch Pad Quadrants

```text
+--------------------------------+--------------------------------+
|  Upper-Left  ->  Rear L2       |  Upper-Right ->  Rear R2       |
|  PS2: Change Camera (Driving)  |  PS2: Secondary Tab R2 (Menus) |
|  PS2: Secondary Tab L2 (Menus) |                                |
+--------------------------------+--------------------------------+
|  Lower-Left  ->  Rear L3       |  Lower-Right ->  Rear R3       |
|  Both: Look Back (Driving)     |  Default: Change Camera        |
+--------------------------------+--------------------------------+
```

- **Rear Touchpad (`rear_touch=on`, default):** Active during driving (4 quadrants above) and in menus/maps (full panel pointer, short tap to click, edge hold to pan map).
- **Front Touchscreen Triggers (`front_touch_triggers=on`, default `off`):** Maps the 4 corners of the front touchscreen directly to `L2` / `R2` / `L3` / `R3` without emitting mouse cursor events.

## Text Entry & Virtual Keyboard

- Text fields (profile name, etc.) automatically open the PS Vita on-screen keyboard (IME).
- Press **`Select + Triangle`** at any time to open the on-screen keyboard manually.
- **`D-Pad Left` / `D-Pad Right`** move the text cursor inside active text fields.

## Control Settings (`ux0:data/NFSCVITA/nfscvita.cfg`)

```ini
# Set ps2_layout=on for classic PlayStation 2 controls, or off for default UG2 Vita controls
ps2_layout=on
ug2_layout=on
digital_gas=on
button_prompts=vita
hide_cursor=on
rear_touch=on
front_touch_triggers=off
```
