# DZ-matter-deadbolt

Battery-powered, Matter-over-Thread motorised deadbolt on a Seeed XIAO nRF54LM20A. An MG90S
continuous-rotation servo turns the thumbturn through 3:1 printed gears; a relay switches
servo power, and two reed switches sense the bolt position.

| Folder | What |
|---|---|
| `lock_matter/` | Matter door-lock firmware (nRF Door Lock and Access Control Add-on v1.2.2, NCS v3.4.1): servo/relay/reeds, auto-relock (2 min default, settable from the controller), battery gauge, Thread SED with a 1 s poll, LockJammed alarm, BLE DFU, Memfault. |
| `servo_confirm/` | Bench firmware: BLE GATT + shell control of the servo, relay and reeds (NCS v3.4.1). Also holds the XIAO board files and the servo/reed driver that `lock_matter` builds against (`BOARD_ROOT`). |

## Hardware

The mechanism with the cover off:

![The XIAO and relay module on a perfboard above the printed gears on the thumbturn](images/mechanism.webp)

The XIAO sits on a perfboard next to the relay module. The servo runs from the 1100 mAh LiPo
through the relay, not through the XIAO's nPM1300, which charges the cell and powers the XIAO.
The reeds have 1 MΩ pull-ups. Pins are listed in `lock_matter/README.md`.
