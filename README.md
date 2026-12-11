# mac-turbo-thermostat

**English** | [한국어](README.ko.md)

A LaunchDaemon for Intel Macs that **turns Intel Turbo Boost off at boot**, then **switches it on and off automatically based on CPU temperature, fan speed and CPU power**.
It runs as root, so it works before anyone logs in and never asks for an administrator password.

- Turbo is off right after boot.
- Switching does not flap: the on and off thresholds are 20°C apart (hysteresis), a condition must hold for a while before it triggers a switch, and minimum dwell times with back-off limit how often Turbo changes.
- The intended state is restored after sleep and wake.
- The real hardware state is verified with CPUID.
- Without the kext, `mode = lpm` caps the CPU with macOS Low Power Mode instead (see [Low Power Mode](#low-power-mode-mode--lpm)).
- A menu bar icon shows whether Turbo is on and why (see [Menu bar icon](#menu-bar-icon)).

## How it works

Setting bit 38 of `IA32_MISC_ENABLE` (MSR `0x1A0`) disables Turbo Boost. User space cannot write MSRs on macOS, so this project relies on
[DisableTurboBoost.kext](https://github.com/nanoant/DisableTurboBoost.kext) (Adam Strzelecki, MIT).

| Kext | Effect | Turbo Boost |
|---|---|---|
| Loaded | Sets bit 38 on every CPU | **OFF** |
| Unloaded | Clears bit 38 | ON |

The daemon (`mac-turbo-thermostatd`) does the following:

1. **At boot**, it loads the kext. It retries until `kernelmanagerd` is ready; if loading still fails, it keeps retrying every 30 seconds.
2. **With `mode = auto`**, it reads temperature, fan speed and power from the SMC every 2 seconds and loads or unloads the kext according to the [automatic control](#automatic-control) rules.
   **With `mode = off`**, it keeps Turbo off.
   **With `mode = lpm`**, it does not use the kext, so steps 1, 3 and 4 do not apply: it turns Low Power Mode on once (see [Low Power Mode](#low-power-mode-mode--lpm)).
3. **After waking from sleep**, it reloads the kext if Turbo should be off but the MSR has been reset.
4. **If another program or the user loads or unloads the kext directly**, it treats that as a manual switch and pauses automatic control for 30 minutes.
   With `mode = off`, the manual state is kept until the next reboot.

The real Turbo state is read, without root, from `CPUID.06H:EAX[1]`, which is 0 while bit 38 is set.
If the kext is loaded but the CPU still reports Turbo as available, the daemon reloads the kext.

## Automatic control

The daemon reads three signals from the SMC and smooths each with a 15-second exponential moving average:

| Signal | SMC key | Description |
|---|---|---|
| Temperature | `TCXC` (falls back to `TCMX`) | CPU package temperature via PECI (`TCMX` is the hottest core) |
| Fan | `F*Ac`, `F*Mn`, `F*Mx` | Speed of the fastest fan, as a percentage of its min–max range |
| CPU power | `PC0R` | CPU rail power in watts |

Turbo switches as soon as any one condition for the transition is met:

| Transition | Conditions |
|---|---|
| **ON → OFF** | **A.** Average temperature ≥ 92°C for 20 s<br>**B.** Average fan ≥ 90% and average temperature ≥ 85°C for 20 s<br>**C.** Instantaneous temperature ≥ 99°C for 30 s (ignores the minimum dwell time and manual pauses)<br>A and B apply only after Turbo has been on for 60 s. |
| **OFF → ON** | **1.** Average temperature ≤ 72°C, average fan ≤ 60% and average CPU power ≤ 20 W for 120 s<br>**2.** Average temperature ≤ 68°C and average CPU power ≤ 10 W for 300 s (**fans ignored**)<br>Both apply only after Turbo has been off for 300 s. Each time Turbo turns off again within 10 minutes of turning on, this wait doubles, up to 30 minutes; it steps back down one level every 30 minutes. |

If the CPU temperature cannot be read 3 times in a row, Turbo is turned off as a fail-safe.

### Why these defaults

The defaults are based on published measurements and on measurements taken on the reference machine (16-inch MacBook Pro 2019, i9-9980HK, Tjmax 100°C).

- **The off and on temperatures are 20°C apart (92°C / 72°C).**
  Under the same load, switching Turbo alone changes the temperature by 12–25°C (one measurement: 90°C / 65°C, 82 W / 31 W).
  With a smaller gap, a sustained load would cycle endlessly: off → cools → on → heats up → off.
- **With Turbo off, a full load settles at about 85°C with the fans at 100%.**
  That is well above 72°C, so Turbo stays off until the work is done.
- **Brief spikes to 95–100°C are normal.** Intel treats operation up to Tjmax as normal.
  Decisions are therefore based on averages and durations rather than instantaneous values, and a 30-second build does not turn Turbo off.
- **Low fan speed is not required for turning Turbo back on.**
  With external displays connected, the dGPU draws about 18 W, and the fans stayed at 99–100% even after the CPU had cooled to 63°C (10-minute measurement).
  That is why rule 2 ignores the fans.
- **CPU power shows whether the work has finished.**
  With Turbo off, the same work runs cooler, so temperature alone cannot distinguish "the work is done" from "it is still running at base clock".
  Power separates the two clearly (about 44 W at full load, about 5 W at idle).
- **Turbo is also turned off under a moderate load that keeps the fans near full speed (rule B).** This favors quiet operation.
  If you prefer performance, raise `off_fan_min_temp` to around 88.

## Requirements

- An Intel Mac (x86_64)
- **A copy of the one `DisableTurboBoost.kext` build that loads with SIP enabled.** The kext is unsigned, and Apple exempts exactly one build of it; [About the kext](#about-the-kext) explains the conditions and lists that build's hashes.
  This repository does not include the kext, and its scripts never download it: **you supply the copy yourself.**
  If the kext is already loaded on your Mac, or a copy of that build is in one of the folders `scripts/install-kext.sh` searches, nothing more is needed.
  On a Mac that has never had it, you first have to get a copy of that exact build on your own; the script verifies it against the hashes before installing it (see [Installation](#installation)).
  Before the kext can load for the first time, you must approve it once in System Settings → Privacy & Security and restart.
- Xcode or the Command Line Tools (to build)

`mode = lpm` needs neither the kext nor its approval: skip step 2 below and install with `sudo ./scripts/install.sh --mode lpm`.

## Installation

### 1. Build

```sh
make        # build as a normal user
make test   # (optional) simulation and config tests
```

Both install scripts below use the binary this builds, so build first.

### 2. Install the kext (skip if one is already loaded, or for `mode = lpm`)

To check whether a DisableTurboBoost kext is already loaded:

```sh
./build/mac-turbo-thermostatd --find-kext  # prints the kext's path, or nothing if none is loaded
```

If it prints a path, you can go on to step 3 and use that kext where it is.
If the kext is in a folder that belongs to an app you plan to remove, run `install-kext.sh` first to copy it to `/Library/Extensions` (see below). If it prints no path:

```sh
sudo ./scripts/install-kext.sh                                  # search this Mac for a copy
sudo ./scripts/install-kext.sh /path/to/DisableTurboBoost.kext  # or install the copy you supply
```

The script downloads nothing; it only installs a copy that is already on your Mac. Without an argument, it searches `/Library/Extensions`, `/Applications`, `/Library/Application Support`
and your `~/Downloads` and `~/Applications` for a `DisableTurboBoost*.kext` that matches the exempted build.
If it finds none, it stops and asks for a path: get a copy of that build yourself and pass its location.

Either way, the script copies the three files of the exempted build, unmodified, into a root-only staging folder and checks them there against the SHA-256 values in [About the kext](#about-the-kext); it refuses a bundle that differs.
Other files in the source (such as `.DS_Store`) are left behind. It then moves the verified bundle to `/Library/Extensions/DisableTurboBoost.kext`, owned by `root:wheel`, and asks macOS to load it.
If a DisableTurboBoost kext is already loaded from another folder, for example one that an app installed, the script copies the loaded kext (unless a copy is already at the destination), checks it the same way, and does not load it again; the daemon loads the new copy from its next start.
On the reference machine, the copy then loaded with no new approval and no restart, because macOS records the approval under the kext's hash.
If an app manages the loaded kext, quit it and remove it from your login items before step 3: it may unload the kext when it quits.
After such a move, macOS may keep reporting the original folder as the kext's location. Once that folder is deleted, `--find-kext` prints no path and says that the folder no longer exists. The daemon is not affected, because it loads the kext from its configured path.

The first time, macOS blocks the kext until you approve it:

1. Open System Settings → Privacy & Security, scroll to the Security section, and allow the blocked system software (shown as "Legacy Developer"). Enter your password when asked.
2. Restart when macOS asks.

After the restart, continue with step 3; you do not need to run the script again.
If the kext has already been approved, it loads right away, which turns Turbo off, and no restart is needed.

Options:

- `--dest /absolute/path.kext` installs to a different location. Pass the same path to `install.sh` with `--kext`.
- `--no-load` installs without asking macOS to load the kext.
- `--any` accepts a build that does not match the exempted one (see [Building the nanoant source yourself](#building-the-nanoant-source-yourself)).

### 3. Install the daemon

```sh
sudo ./scripts/install.sh              # install and start
sudo ./scripts/install.sh --mode lpm   # or: Low Power Mode instead of the kext
sudo ./scripts/install.sh --no-menu    # without the menu bar icon (kept off later; --menu adds it back)
```

`--mode auto|off|lpm` writes that mode into the config (an existing config keeps all its other settings). Without it, an existing config's mode is kept; a new install uses `auto`.
With `mode = lpm`, the installer does not need a kext. It first checks that this macOS has the Low Power Mode setting. A kext path it already knows (1–3 in the list below), or the path of a kext that is loaded now, is kept for a later change of mode.

For `auto` and `off`, `install.sh` picks the kext in this order:

1. The path given with `--kext /absolute/path/DisableTurboBoost.kext`
2. `kext =` in an existing `/usr/local/etc/mac-turbo-thermostat.conf`
3. The kext an earlier install passed to the daemon (from the installed LaunchDaemon plist)
4. `/Library/Extensions/DisableTurboBoost.kext`, where `install-kext.sh` puts it
5. A DisableTurboBoost kext that is already loaded, wherever it is

It warns if the kext it picks does not match the exempted build.
If it finds no kext, it prints the steps above and, when run in a terminal, offers to run `install-kext.sh` for you; run `install.sh` again afterwards.
The daemon reads the kext's bundle identifier from the kext itself, so there is nothing else to configure.

The installer puts these files in place:

| Item | Path |
|---|---|
| Binary | `/usr/local/libexec/mac-turbo-thermostatd` |
| Config | `/usr/local/etc/mac-turbo-thermostat.conf` (an existing file is kept; it is validated with the new binary before anything is installed) |
| LaunchDaemon | `/Library/LaunchDaemons/io.github.yourbestdeveloper.mac-turbo-thermostat.plist` |
| Log | `/var/log/mac-turbo-thermostat.log` |
| Saved Low Power Mode setting | `/var/db/mac-turbo-thermostat.lpm` (the daemon creates it when `mode = lpm` takes effect and deletes it after leaving `lpm` or on uninstall) |
| Menu bar icon | `/usr/local/libexec/mac-turbo-thermostat-menu`, started by `/Library/LaunchAgents/io.github.yourbestdeveloper.mac-turbo-thermostat.menu.plist` (not installed with `--no-menu`; that choice is kept in `/usr/local/etc/mac-turbo-thermostat.nomenu`) |
| Daemon state for the icon | `/var/run/mac-turbo-thermostat.status` (rewritten every `interval` seconds, 2 by default, while the daemon runs) |

macOS may show a "Background Items Added" notification after installation.

> An app that loads or unloads the same kext will interfere with this daemon if it runs as a login item.
> Remove any such app from your login items and run it only when you want to switch manually.

## Configuration

[`config/mac-turbo-thermostat.conf`](config/mac-turbo-thermostat.conf) lists every setting with an explanation. The installed copy is `/usr/local/etc/mac-turbo-thermostat.conf`. After editing it, validate and apply the changes:

```sh
/usr/local/libexec/mac-turbo-thermostatd --check-config     # validate
sudo launchctl kill HUP system/io.github.yourbestdeveloper.mac-turbo-thermostat   # reload without restarting
```

| Goal | Settings to change |
|---|---|
| Turbo always off | `mode = off` |
| No kext | `mode = lpm` (see [Low Power Mode](#low-power-mode-mode--lpm)) |
| Quieter operation | Lower `off_temp`, `on_temp`, `off_fan_pct`, `off_fan_min_temp` |
| Performance first | Raise the same values |
| A different kext | `kext = /absolute/path` (requires a daemon restart) |

- Keep the on and off temperatures **at least 18–20°C** apart.
- Invalid settings are rejected, for example `on_temp ≥ off_temp`, `idle_on_temp > on_temp`, `critical_temp ≤ off_temp`, out-of-range values, `nan` and unknown keys.
  - If a reload is rejected while the daemon is running, the previous settings stay in effect.
  - If the config is invalid at boot, the daemon runs with `mode = off` (Turbo off).
- Changing `mode` clears any manual-switch pause: `off → auto` starts automatic control immediately, and `auto → off` turns Turbo off immediately.
  Changing to `lpm` turns Low Power Mode on and unloads the kext. Changing from `lpm` turns Turbo off with the kext first, then restores your Low Power Mode setting; if Turbo cannot be turned off (for example, there is no kext), Low Power Mode stays on until it can.

## Low Power Mode (`mode = lpm`)

With `mode = lpm`, the daemon does not use the kext. It turns on macOS Low Power Mode once, for every power source (power adapter, battery, UPS); this is the same setting as System Settings → Battery → Low Power Mode.
XCPM then caps the CPU ratio at `machdep.xcpm.lpm_plimit_max_100mhz_ratio`: 26, that is 2.6 GHz, on the reference machine.
Use it on a Mac where the kext cannot be loaded, or if you would rather not install a kernel extension.
It needs a Mac that has the Low Power Mode setting (`pmset -g custom` lists `lowpowermode`); `install.sh --mode lpm` refuses to install on one that does not. If the setting cannot be changed, the daemon logs an error, retries every 30 seconds, and meanwhile keeps Turbo off with the kext if one is available.

```sh
sudo ./scripts/install.sh --mode lpm   # a new install, or switch an existing one
```

You can also set `mode = lpm` in the config and reload it.

| | Kext (`auto`, `off`) | Low Power Mode (`lpm`) |
|---|---|---|
| CPU limit (reference machine) | 2.4 GHz base clock (Turbo fully off) | 2.6 GHz (XCPM's Low Power Mode cap) |
| Kext, SIP exception, approval | Required | Not needed |
| Switching by temperature | Yes (`auto`) | No: on all the time |
| Side effects | None | See below |

How the daemon handles it:

- **It saves your own setting first.** Before its first change, the daemon records your Low Power Mode setting for each power source in `/var/db/mac-turbo-thermostat.lpm`.
  When you change `mode` to `auto` or `off`, or run `uninstall.sh`, it puts that setting back, one power source at a time: a source where Low Power Mode is still on gets your setting back, and one where you have turned it off yourself stays off.
- **It never switches Low Power Mode by temperature.** Every switch has visible, system-wide effects (see below), so the daemon sets it once and leaves it.
- **Your manual change wins until the daemon restarts.** If you turn Low Power Mode off, the daemon only logs it; it turns it on again at its next start, for example after a reboot.
- **The kext is not used.** If a DisableTurboBoost kext is loaded when `lpm` takes effect, the daemon unloads it.
- **The setting persists.** macOS keeps Low Power Mode on across sleep and reboots, even if the daemon stops. Stopping the daemon leaves it on; uninstalling restores your setting.
- If the config is invalid at boot, the daemon falls back to `mode = off` (Turbo off with the kext) and leaves Low Power Mode as it is. After you fix the file and reload it, the mode in the file takes effect; with `auto` or `off`, that restores your Low Power Mode setting.

Low Power Mode changes more than the CPU limit. The effects below are expected on an Intel Mac; they come from Apple's documentation, an analysis of macOS 15 system files and user reports, not from measurements on the reference machine.

| Area | Expected effect |
|---|---|
| Display | The built-in display is dimmed. External displays keep their brightness and refresh rate. |
| Discrete GPU | macOS asks the GPU for a lower-power mode. Users report idle GPU power dropping from about 18 W to 5 W, but only when every display runs at 60 Hz; at higher refresh rates the effect is small or none. |
| Safari | Animations are limited to 30 fps and videos do not autoplay. Other browsers and apps are not affected. |
| Background work | Maintenance such as Spotlight indexing, backups and updates is deferred. iCloud Photos sync pauses. Handoff is turned off. |
| Menu bar | The battery icon turns yellow. |
| Fans | Quieter only indirectly, through the lower CPU limit. |

`lowpowermode` is not documented in `man pmset`, so a macOS update could change how it behaves.
To see the effect on your Mac, compare `--monitor 2` (see [Checking status](#checking-status)) with Low Power Mode on and off.

## Checking status

```sh
./scripts/status.sh                                    # Turbo, daemon, sensors, recent log
sudo ./scripts/status.sh                               # also loads all cores and measures the real frequency
/usr/local/libexec/mac-turbo-thermostatd --monitor 2   # live temperature, fan, power and averages (no root needed)
/usr/local/libexec/mac-turbo-thermostatd --status      # Turbo and Low Power Mode state (exit code 0 = Turbo OFF, 1 = ON)
```

With `mode = lpm`, `--status` reports Turbo as ON, with exit code 1 (Low Power Mode caps the clock without turning Turbo off), and shows `Low Power Mode ON` with the cap on a second line.

The log (`/var/log/mac-turbo-thermostat.log`) records the reason and sensor values for every switch and, in `auto` mode, a one-line status summary every 10 minutes.

## Menu bar icon

`install.sh` also adds a menu bar icon for every user who logs in. It only shows the daemon's state; it never switches Turbo itself and runs without root.

| Icon | Meaning |
|---|---|
| Bolt | Turbo ON |
| Crossed-out bolt | Turbo OFF |
| Leaf | `mode = lpm` with Low Power Mode on |
| Warning triangle | Needs attention: the daemon is not running or not responding, Turbo could not be turned off yet and the daemon is retrying, `mode = lpm` could not turn Low Power Mode on, or the config is invalid |

The state shown is the one the CPU reports (CPUID), so it is correct even when another app has switched Turbo.
If the daemon has found that CPUID does not follow the kext on this Mac, the icon shows the daemon's own state instead.
Its menu shows:

- Why Turbo is in its current state, and since when (for example `hot · 7 min ago`, or `changed outside this daemon`)
- The mode and, after a manual switch, when automatic control resumes
- In `auto` mode, CPU temperature (current and average), fan speed and CPU power, plus the temperatures at which Turbo turns off and back on
- In `auto` mode with Turbo off, the earliest time Turbo can come back on
- Low Power Mode and its CPU cap, if it is on

**Show Temperature in Menu Bar** adds the average CPU temperature next to the icon (in `auto` mode, while the daemon is running). **Open Log** opens the daemon log in Console. **Quit Menu Bar Icon** hides the icon until the next login (or the next run of `install.sh`) and does not affect the daemon.

To remove the icon for good, run `sudo ./scripts/install.sh --no-menu`; later runs of `install.sh` keep it off until you pass `--menu`.
Like any run of `install.sh`, this restarts the daemon: any manual-switch pause is cleared and, except with `mode = lpm`, Turbo starts OFF again.

The icon reads `/var/run/mac-turbo-thermostat.status`, which the daemon rewrites on every check (every `interval` seconds, 2 by default) and also while it retries turning Turbo off at boot or after wake.
If the file is missing or the daemon process that wrote it is gone, the icon reports the daemon as not running.
If the process exists but the file is more than 15 seconds old (or 5 × `interval`, if that is longer), it reports the daemon as not responding; for 60 seconds after wake it keeps showing the last written state instead, until the daemon's next check.
In both cases it asks `mac-turbo-thermostatd --status` for the Turbo state.

## Uninstalling

```sh
sudo ./scripts/uninstall.sh                 # remove the daemon only (the current Turbo state is kept)
sudo ./scripts/uninstall.sh --enable-turbo  # remove the daemon and turn Turbo on
sudo ./scripts/uninstall.sh --purge         # remove the daemon and delete the config and log
```

The two options can be combined. Every form also removes the menu bar icon. None of these removes the kext itself.
If `mode = lpm` changed Low Power Mode, every form of `uninstall.sh` restores your own setting (a power source where you have turned Low Power Mode off yourself stays off).

## Tests

`make test` runs two things:

- A simulation that runs the daemon's control code unchanged, with only the sensors, the kext and the clock replaced by fakes. Its thermal model is calibrated against measurements from the reference machine.
- Regression tests for the config parser.

Simulation results (default settings unless noted):

| Scenario | Result |
|---|---|
| Idle after boot | ON after 300 s |
| 30 minutes of full load | OFF after 58 s, 1 switch during the load, ON 188 s after the load ends |
| A 30-second build every 2 minutes | 0 switches (stays ON) |
| 60 minutes of moderate load | OFF once by rule B, ON 120 s after the load ends |
| Fans stuck at 100% (external displays) | ON after 300 s of idle (rule 2) |
| A load that runs hot with Turbo on and cool with it off | 5 switches in 60 minutes (back-off) |
| Full load right after Turbo turns on (`min_on` set to 600 s) | OFF after 63 s by rule C |
| One failed temperature read every 10 s under full load | No effect (OFF after 58 s) |
| Manual switch, sensor loss, MSR reset, kext load failure at boot, mode change | Handled as intended |
| `mode = lpm`: on once without loading the kext, unloading a loaded kext, a manual change, changes to and from `auto`/`off`, a setting left from an earlier `lpm`, `pmset` failures (including for one power source only), a kext that fails to load when leaving `lpm`, a macOS without the setting, an invalid config at boot and its later fix | Handled as intended |

A parser test also checks how the `pmset -g custom` output is read, and another test checks the status file that the menu bar icon reads.

On real hardware, the following have been tested on the reference machine with macOS 15.7 and SIP enabled: moving a loaded kext out of an app's folder, installation, automatic switching, sleep and wake, a restart, and the menu bar icon.
`mode = lpm` has not been tested on real hardware yet.

## About the kext

### When it loads with SIP enabled

The kext is unsigned. It still loads with SIP enabled because **Apple exempts one specific build by its hash.**
Apple's `/Library/Apple/System/Library/Extensions/AppleKextExcludeList.kext` contains a list named `OSKextSigExceptionHashList`,
which includes this entry:

```
f5b755b280b4e501bacd72362f0bb26d006d1762 = <bundle id> 0.0.1
```

The hash is the ad-hoc cdhash that `kext_tools` computes over the whole bundle. A copy of this build on the reference machine
was verified to match it exactly, even after the bundle folder was renamed.

- **Do not change any file inside the bundle.** Even deleting the leftover `Contents/Info.plist~` changes the hash, so the bundle no longer matches the exception list.
  Signing the bundle with `codesign` has the same effect.
- **The path, folder name, owner and extended attributes do not affect the hash.** To load, however, the bundle must be owned by `root:wheel`.
- **The user approval is recorded under the same hash** (in `/var/db/SystemPolicyConfiguration/UAKL.plist`).

The exempted build contains exactly these three files, with these SHA-256 hashes:

| File | SHA-256 |
|---|---|
| `Contents/MacOS/DisableTurboBoost` | `f81f003ccd5827122a41c39bddb78e4ffff37d84718a647dbd5fc3c6a92f987c` |
| `Contents/Info.plist` | `1de21bfa5521f32055f6b91a56552aa062e412ba517f9968a9bd2076cc1eee28` |
| `Contents/Info.plist~` | `a8aac919a47fb74339ac09366161efb90cc22dba0926d23413bd0ec615ffff06` |

`install-kext.sh` refuses a bundle that does not match these values unless you pass `--any`; `install.sh` only warns.
This repository does not provide the build, so a Mac that does not have it yet needs a copy you supply yourself.

### Installing on a new Mac

`scripts/install-kext.sh` performs steps 1 and 2 below (see [Installation](#installation)). To do the same by hand with a bundle that matches the hashes above:

1. Copy it, unmodified, to a root-owned location (for example `/Library/Extensions/`) with `ditto` or `cp -R`, then set the owner with `sudo chown -R root:wheel <path>`.
2. Run `sudo kmutil load -p <path>`.
3. Allow it in System Settings → Privacy & Security, then restart.
4. Install the daemon with `sudo ./scripts/install.sh --kext <path>`. You can omit `--kext` if the path is `/Library/Extensions/DisableTurboBoost.kext`.

Note: both this procedure and `install-kext.sh` are derived from the mechanism described above. Neither has been tested end to end on a fresh Mac yet.

### Building the nanoant source yourself

The source still builds with current Xcode. However, your build has a different hash, which is not on the exception list, so **it will not load with SIP enabled, and no approval button appears.**
To use your own build, you need one of the following:

- An Apple-issued Developer ID certificate that is enabled for kext signing, plus notarization
- `csrutil enable --without kext`, run from Recovery (this weakens system security)

Then install it with `sudo ./scripts/install-kext.sh --any /path/to/DisableTurboBoost.kext`.

### Without the kext

If you cannot get the exempted build, or prefer not to load a kernel extension, use [`mode = lpm`](#low-power-mode-mode--lpm).

### Other caveats

- **The AuxKC entry is tied to the kext's path.** Do not move or delete the kext folder once it is installed.
- **Other apps that manage the same kext can conflict with the daemon.** If such an app unloads or reloads the kext when it quits or when the Mac wakes, the daemon treats that as a manual switch and pauses automatic control for 30 minutes.
- **If Apple removes the entry from the exception list, the kext will no longer load.** After a macOS update, check with `./scripts/status.sh`.

## Files

| Path | Description |
|---|---|
| `src/mac-turbo-thermostatd.c` | The daemon: control logic, kext handling, power events |
| `src/smc.c`, `src/smc.h` | AppleSMC reader (temperature, fans, power) |
| `src/menu/main.swift` | Menu bar icon (reads the daemon's status file) |
| `config/mac-turbo-thermostat.conf` | Default settings and their rationale |
| `launchd/io.github.yourbestdeveloper.mac-turbo-thermostat.plist` | LaunchDaemon definition |
| `launchd/io.github.yourbestdeveloper.mac-turbo-thermostat.menu.plist` | LaunchAgent definition for the menu bar icon |
| `scripts/install-kext.sh` | Verifies a copy of the kext that you supply or that is already on the Mac, and installs it to `/Library/Extensions` |
| `scripts/install.sh`, `scripts/uninstall.sh` | Install and remove the daemon and the menu bar icon |
| `scripts/status.sh` | Shows the Turbo state, the daemon, the sensors and the recent log |
| `tests/` | Simulation and config parser tests (`make test`) |

## License and credits

mac-turbo-thermostat is released under the [MIT License](LICENSE).

This project controls Turbo Boost through [DisableTurboBoost.kext](https://github.com/nanoant/DisableTurboBoost.kext)
(Copyright © 2012 Adam Strzelecki, MIT License). This repository contains neither the kext binary nor its source code, and its scripts never download them.
