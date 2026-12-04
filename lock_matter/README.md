# lock_matter

Matter-over-Thread door-lock firmware for the XIAO nRF54LM20A deadbolt. Based on
`applications/matter-door-lock-app` from the nRF Door Lock and Access Control Add-on v1.2.2
(NCS v3.4.1, ncs-matter v1.0.1).

## What differs from the add-on app

- **Real bolt:** `BoltLockManager` drives `servo_confirm/src/lock.c` + `servo.c` (compiled in
  from there, shared with the bench firmware). Lock/Unlock run the servo until the target reed
  closes, stopping after `CONFIG_LOCK_MOVE_TIMEOUT_MS` (2000). LockState comes from the reeds:
  Locked, Unlocked, or NotFullyLocked (bolt between the reeds). A reed change with no move
  running is reported with source Manual; the boot state also comes from the reeds.
- **LockJammed:** a move that ends without reaching its target reed (timeout, or both reeds
  closed) sets LockState from the reeds (usually NotFullyLocked) and sends the DoorLockAlarm
  event with LockJammed. lock.c has already cut the servo and relay; there is no retry, so the
  next command or the auto-relock tries again. The add-on's test event trigger for the same
  alarm is still registered.
- **Auto-relock:** AutoRelockTime defaults to 120 s (`lock.zap`) and is persisted, so a change
  from the controller (another delay, or off = 0) survives reboots and updates.
- **Power:** Thread SED, ICD slow poll 1000 ms, fast poll 200 ms (`prj.conf`). No shells
  (Zephyr, Matter, OpenThread, Matter test): their UART receiver keeps the HF clock running.
  printk and logs go out on the USB console, except in the door build (`release.conf` turns
  logging, printk and the console off). The reeds use PORT sense (`sense-edge-mask` on gpio1)
  instead of GPIOTE IN channels, which kept the PERI power domain on in idle (about 16 µA).
  The LSM6DS3 IMU node and its bus (i2c30) are disabled in the overlay. The unused on-board NOR
  flash is put in deep power-down at boot (`src/nor_dpd.c`). The door build idles at about
  25 µA from the battery (PPK2 at 4.06 V, XIAO with reeds and relay module).
  `ssed_test.conf` switches to SSED (CSL every 1 s): it averaged the same, since the lower
  floor is eaten by slower subscription keep-alives, so the door build stays SED.
- **BLE DFU:** the add-on's DFU SMP service (the `dfu_smp` snippet's options, in `prj.conf`),
  started at boot because the XIAO has no DFU button; connectable advertising every 5 s as
  "MatterLock". MCUboot is overwrite-only (compressed slot 1), so there is no revert: a bad
  image needs the USB cable. SMP needs no pairing (see "Signing key"); MCUboot only takes
  images signed with the lock's own key, and the SMP storage-erase command is off.
- **Memfault:** coredumps (RAM-backed), reboot reasons, Bluetooth stats, logs and lock
  metrics (`lock_moves`, `lock_jams`, `lock_manual_turns`, `lock_move_ms_total`;
  `memfault_config/`), served over the Memfault Diagnostic Service on the same BLE
  advertising. Nothing leaves the lock until something connects and forwards it: see
  "Upload Memfault data".
- **Battery (Power Source cluster):** the nPM1300 measures the LiPo and nRF Fuel Gauge gives
  the state of charge (`src/battery.cpp`), reported on endpoint 1 (Power Source device type,
  features Battery + Rechargeable) and to Memfault (`battery_soc_pct`, `battery_mv`). See
  "Battery".
- **XIAO files:** `boards/xiao_nrf54lm20a_nrf54lm20a_cpuapp_internal.overlay` (pins as in
  servo_confirm: servo PWM21 on D3, reeds D1/D2, relay D10; SDC as the Bluetooth controller;
  usbhs off) and the MCUboot overlay/conf under `sysbuild/mcuboot/boards/`.
- **Internal RRAM only** (`FILE_SUFFIX=internal`): MCUboot 40 KB, slot 0 1176 KB, compressed
  slot 1 768 KB, factory data 4 KB, settings 48 KB. `sysbuild_internal.conf` adds
  `SB_CONFIG_MATTER_ADD_ON=y` and drops `SB_CONFIG_PARTITION_MANAGER=y` (both wrong in the
  add-on's copy for this build).
- The XIAO has one button: Matter's function button (commissioning, factory reset). There is
  no local lock toggle.
- **LEDs off in normal use:** no lock-state LED, and the blue status LED only blinks while the
  commissioning window is open (slow while advertising, fast with a phone connected).
  `StatusLedEventHandler` in `app_task.cpp` replaces the board's default handler, which kept
  it solid on while on Thread. Identify still blinks the red LED; the factory-reset blink is
  unchanged. The XIAO's RGB LED is active low.

## Buzz + door

The intercom buzzer (`nordic-stuff/intercom_buzzer`) has a second lock endpoint, "Buzz + door",
that buzzes the street door and also unlocks this bolt. Google Home routines can't unlock a
lock, so the buzzer signs a UDP message to the Thread network both are on, with no hub in the
path.

`src/door_link.cpp` listens on UDP port 49513. A message is `BZD1`, a 32-bit counter and the
first 16 bytes of HMAC-SHA256 over those 8 bytes. A valid signature with a counter higher than
the last one (kept in settings as `doorlink/rx`) unlocks through `BoltLockManager` with source
ProprietaryRemote, so Home sees the event, and AutoRelockTime applies as for any other unlock:
with auto-relock off in Home, the door stays unlocked until someone locks it. A bad signature
or an old counter does nothing. The listener only runs when a message arrives, so it adds no
idle current.

The key is shared with the buzzer. `lock_matter/door_link_key.conf` (gitignored) holds one
line, `CONFIG_DOOR_LINK_KEY="<64 hex digits>"`, the same as the buzzer's. Without the file,
the build leaves the door link out (`door_link_off.conf`). Rotate the key by rebuilding and
updating both devices.

## BLE fallback

In a power cut the hub (the Thread border router) goes down with everything else, and Home
can't reach the lock, which keeps running on its battery. `src/ble_fallback.cpp` watches the
Thread network data: 30 seconds after it finds no border router there
(`CONFIG_LOCK_BLE_FALLBACK_DELAY_S`; noticing that the hub is gone takes a few minutes on its
own), whether the lock is detached or the hub has just dropped out of the mesh, it advertises the
add-on's Nordic UART Service as "MatterLock" every second or so. It stops once a border router
is back.

To use it, open the UART screen in nRF Toolbox on the phone, connect to MatterLock and enter the
passkey when Android asks for it. Add two text macros, `Lock` and `Unlock`. The lock answers with
`locking`/`locked` and `unlocking`/`unlocked`. There's no bonding, so the phone asks for the
passkey on every connection.

Pairing is LE Secure Connections only and is refused whenever the fallback is off, so the
passkey can't be tried while Home works. A fixed passkey gives away about one bit per failed
pairing attempt, so after 3 failures pairing is refused for 15 minutes, then 30, doubling up to
8 hours. The failure count and the level are kept in settings (`blefb/lock`), so a reboot
doesn't reset them, and a successful pairing clears both. While the fallback runs, a link that
hasn't started pairing within 30 seconds is dropped, so a stray connection can't hold the lock's
only BLE link. That also cuts off BLE updates and Memfault uploads, and its advertising takes the
place of the SMP advertising: both wait until Thread is back. A lock with no Thread network
configured (not commissioned yet, or factory reset) never starts the fallback.

The passkey stays out of git: `lock_matter/ble_passkey.conf` (gitignored) holds one line,
`CONFIG_LOCK_BLE_PASSKEY=<0-999999>`. The phone takes it as six digits, with leading zeros.
`CMakeLists.txt` stops if the file is missing. The passkey is still in the lock's flash, so
anyone who takes the lock off the door and reads it over SWD has it.

## Battery

`src/battery.cpp`, after the NCS `npm13xx_fuel_gauge` sample:

- Every 60 s on battery (5 s with USB power) it reads the nPM1300's battery voltage, current
  and temperature and runs nRF Fuel Gauge. On the v1.0 hardware the PMIC's I2C is SDA P1.18 /
  SCL P1.17. Charger: 4.15 V, 150 mA, 10 k NTC (board DTS). The PMIC regulators stay disabled
  in the app overlay, so LDO1 keeps its power-on state.
- **Move current:** the gauge never sees a move. The servo (battery -> relay -> servo)
  bypasses the nPM1300, and updates wait until 2 s after a move (the voltage recovers from
  the sag). Each move adds `CONFIG_LOCK_BATTERY_MOVE_CURRENT_MA` (300 mA) for its duration to
  the next update's current. Measured at 3.9 V: the servo averages 187 mA over a move (lock
  0.61 s, unlock 0.67 s); the relay coil plus the awake XIAO take 110 mA from the battery.
- **Idle current:** IBAT isn't accurate under 5 mA and steps by about 1.09 mA in the 1 A range,
  so idle reads as 0 or a full step, and the gauge overestimated the drain about tenfold. On
  battery, a reading under 5 mA is replaced by `CONFIG_LOCK_BATTERY_IDLE_CURRENT_UA` (45 µA:
  about 25 µA of idle plus self-discharge), and each update ends with
  `nrf_fuel_gauge_idle_set()` so the gauge knows what the sleep until the next one costs.
- **Discharge limit:** the board DTS keeps the nPM1300's 1000 mA range. The 200 mA range
  would fit the measured peak, but the idle current is below the gauge's resolution in either
  range and moves are added from Kconfig, so it would gain little, while going over the limit
  would brown out the XIAO mid-move.
- **Matter:** Power Source on endpoint 1 (EndpointList 0, 1): BatPercentRemaining,
  BatVoltage, BatChargeLevel (Warning < 20 %, Critical < 10 %), BatChargeState,
  BatReplaceability NotReplaceable, BatFunctionalWhileCharging. Each attribute change is a
  report that wakes the radio, so the voltage is only written after a 50 mV change and the
  percentage (0.5 % steps) once the SoC is 0.375 % away from the published value, so a SoC
  sitting on a rounding boundary doesn't report at every update.
- **Memfault:** the built-in `battery_soc_pct` / `battery_soc_pct_drop` and `battery_mv`, per
  heartbeat (every 6 h). `battery_mv` is the raw reading, so it shows a real drain whatever the
  gauge says.
- The gauge state is saved to settings (`lock/fuel_gauge`) every hour and when a charge
  completes, so an update or a reset resumes it.
- **Battery model:** `src/battery_model.inc` is nPM PowerUP's bundled LP602760 (1000 mAh)
  model, the closest to this 1100 mAh LiPo; a model smaller than the cell reads empty early
  rather than late. Profiled at 4, 22 and 47 °C.
- **Temperature:** if the NTC reading is outside -30..80 °C (no thermistor fitted), the gauge
  uses the PMIC's die temperature and logs it once. A missing NTC would also stop the charger
  (it reads as too cold): check the boot log.

After a change to `src/default_zap/lock.zap`, regenerate the data model with
`west zap-generate` from the add-on workspace, then run `clang-format` with the add-on's
style on `zap-generated/`.

## Signing key

MCUboot boots only images signed with the lock's own ed25519 key,
`lock_matter/keys/mcuboot-ed25519.pem`. The folder is gitignored: **the key is never
committed**. Keep a backup somewhere safe. Lost key: BLE and Matter OTA updates stop working,
and a new key needs the USB flash with erase below.

The build takes the key as an absolute path, in quotes (a Kconfig string), and refuses to
build without it (`CMakeLists.txt` rejects MCUboot's public demo keys, which would let anyone
in BLE range install their own firmware). A new key:
`python bootloader/mcuboot/scripts/imgtool.py keygen -k lock_matter/keys/mcuboot-ed25519.pem -t ed25519`.

Why not BLE pairing instead: with bonding on, Matter puts its BLE advertising on identity 1
and gives it a new address at every boot, which also drops the bonds, so every reboot or
update would need a button press to pair again.

## Memfault project key

`lock_matter/memfault_key.conf` (gitignored) holds one line,
`CONFIG_MEMFAULT_NCS_PROJECT_KEY="<key>"`, with your Memfault project key. `CMakeLists.txt`
adds it to the build and stops if the file is missing. The key only lets a device post data
to the project, and the lock hands it to anyone who connects over BLE (that's how a gateway
knows where to upload), so it isn't a real secret, but it stays out of git.

Set `CONFIG_MEMFAULT_NCS_DEVICE_ID` in `prj.conf` to your own ID, one per lock: Memfault
merges data from devices with the same ID.

## Build

In an nRF Door Lock and Access Control Add-on v1.2.2 workspace (NCS v3.4.1). Before the first
build, create the files the build stops without, all gitignored:

- `lock_matter/memfault_key.conf`: `CONFIG_MEMFAULT_NCS_PROJECT_KEY="<key>"` ("Memfault project key").
- `lock_matter/ble_passkey.conf`: `CONFIG_LOCK_BLE_PASSKEY=<0-999999>` ("BLE fallback").
- `lock_matter/keys/mcuboot-ed25519.pem`: the lock's MCUboot signing key ("Signing key").
- `lock_matter/door_link_key.conf` (optional): `CONFIG_DOOR_LINK_KEY="<64 hex digits>"`, the same
  key as the buzzer ("Buzz + door"). Without it the build leaves the door link out.

This repo can live anywhere: run west from the workspace, with absolute paths to the repo
(`<repo>`):

```
cd <workspace>
west build -p -b xiao_nrf54lm20a/nrf54lm20a/cpuapp -d <repo>/lock_matter/build <repo>/lock_matter -- \
  -DBOARD_ROOT=<repo>/servo_confirm -DFILE_SUFFIX=internal \
  -DSB_CONFIG_BOOT_SIGNATURE_KEY_FILE=\"<repo>/lock_matter/keys/mcuboot-ed25519.pem\"
```

Outputs in `build/`: `merged_xiao_nrf54lm20a_nrf54lm20a_cpuapp.hex` (MCUboot + factory data +
app), `lock_matter/zephyr/zephyr.signed.bin`, `matter.ota`, `dfu_application.zip`.

For the build that stays on the door, add `release.conf` (hardware watchdog; logs, printk and
console off) with `-Dlock_matter_EXTRA_CONF_FILE=<repo>/lock_matter/release.conf`.

## Flash (USB, first install or recovery)

The XIAO's on-board probe is CMSIS-DAP, so `west flash` doesn't apply: write the merged hex
with a CMSIS-DAP programmer that supports the nRF54LM20A. Filling the gaps with 0xFF up to
0x1FD000 also clears old settings and slots.

Reflashing while this firmware runs: MCUboot (`CONFIG_FPROTECT`) write-protects its own
region 0x0-0x9FFF until reset, so writing from 0x0 fails. If MCUboot is unchanged, write from
0xA000 (app, factory data, settings) instead. A new MCUboot (e.g. a new signing key) needs a
full chip erase first, then the whole image from 0x0. That clears the fabric: remove the lock
from the controller and add it again (same QR code).

## Update over BLE

Send `zephyr.signed.bin` (or `dfu_application.zip`) to "MatterLock" with nRF Connect Device
Manager. Matter settings and the fabric survive an update. An image signed with another key
uploads fine, but MCUboot rejects it at the reset and keeps the running app.

SMP has no pairing, so `src/smp_reset_guard.cpp` refuses `os reset` (access denied) unless
MCUboot has an image waiting in slot 1 (marked for test or confirmed): a DFU still ends with its
reset, but nobody in range can reboot the lock on a whim. To reboot it without an update,
power-cycle it.

## Final build

When an image goes on the door to stay:

1. Build it and update over BLE.
2. Upload `build/lock_matter/zephyr/zephyr.elf` **from the same build** to Memfault (Software,
   Symbol Files; or the `memfault` CLI). Memfault matches the ELF by build id: any rebuild
   needs its own ELF, and an ELF uploaded later doesn't fix crashes already reported. Keep a
   copy of the ELF.
3. Bump `VERSION` and `CONFIG_MEMFAULT_NCS_FW_VERSION_PREFIX` together for a release worth
   telling apart in Memfault.

## Upload Memfault data

Connect to "MatterLock" with nRF Connect Device Manager: it reads the chunks from the Memfault
Diagnostic Service and posts them with the project key the lock provides. The lock keeps them
in RAM (lost on a battery pull, except the last coredump). Heartbeats come every 6 h and 8 KB
holds about 50, or 12 days. When it's full the newest are dropped, so an upload returns the
oldest data waiting: upload again later for a fresh reading. Metrics need the build's symbol
file, like crashes do: without it Memfault holds heartbeats as `SymbolFileMissing` and doesn't
backfill them when the file arrives.

## Commission

- Short-press the XIAO button to open the commissioning window (1 hour). Holding it 3 s
  starts a factory reset (LEDs blink); release within the next 3 s to cancel.
- The console prints the QR code at boot (not in the door build, which has no console). Use
  the QR code rather than the manual code: the
  manual code only carries the top 4 bits of the discriminator, so two test devices can share
  it.
- Test values: VID 0xFFF1 / PID 0x8005 with the SDK's stock test DAC for that PID,
  discriminator 0xF01, passcode 20202021, product name "Deadbolt" (`prj.conf`). Google Home
  keeps only one device per test VID/PID with the stock DAC, even with different serial
  numbers, so each test device needs its own PID; once the Google account has a Developer
  Console project, each VID/PID must be registered there as well.
- PID, serial and discriminator are factory data: changing them needs the USB flash (MCUboot
  unchanged, so from 0xA000), which also clears the fabric.

## Known issues

- No console commands (shells off for power). For bench debugging, build into another folder
  with `-Dlock_matter_CONFIG_SHELL=y -Dlock_matter_CONFIG_MEMFAULT_SHELL=y`, update to it, and
  update back to the normal build afterwards; don't leave it on the battery.
  `mflt test assert`, then an upload, is the coredump test.
- Coredump buffer: 8 KB in its own RAM region at the top of RAM (`MFLT_COREDUMP` at
  0x2007DC00, board overlay). In plain `.noinit` it sat under MCUboot's main stack, and
  MCUboot overwrote it on the reboot after a crash ("Invalid coredump footer" in Memfault).
- Memfault shows crashes as "at Unknown Location" without the build's symbol file.
- `CONFIG_MEMFAULT_METRICS_MEMORY_USAGE=n`: Memfault's heap metrics read the Zephyr system
  heap, which this build doesn't have (Matter has its own), and the link fails.
