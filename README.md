# Pitar

Pitar is an add-on for [PiPedal](https://github.com/rerdavies/pipedal), the guitar effects host,
for an "ampless" electric guitar with a Raspberry Pi 5 built into it. It is a set of C++20
sources plus a Python patch package that copies them into PiPedal's source tree and hooks them
into PiPedal's build and code.

Pitar adds:

- A 1.54" 200x200 black-and-white e-paper display (SSD1681 controller, SPI0) showing the
  preset, battery and dial screens.
- Three buttons and one potentiometer, read through an MCP3208 analog-to-digital converter
  (ADC) on SPI1 every 25 ms.
- Battery telemetry from a MAX17048 fuel gauge over I2C.
- An automatic low-battery shutdown with a grace period and an escape hatch.
- Power LED control through PiPedal's root helper service, `pipedaladmind`.
- Three modes, cycled by the Mode button: presets and telemetry, input volume, and noise gate
  threshold.
- A settings file, `/etc/pitar/config.txt`, applied as soon as it's saved (no restart).
- Differential audio: the guitar's noise "antenna" channel is subtracted from its pickup channel.

This README describes Pitar v0.9.5. Pitar is written for PiPedal **v2.0.111** and has only been
built and tested against that release.

---

# How Pitar fits into PiPedal

## Hooks

The patch script adds these calls to PiPedal:

| Where in PiPedal                         | Call                                       | Notes                                               |
| ---------------------------------------- | ------------------------------------------ | --------------------------------------------------- |
| End of `PiPedalModel::Load()`            | `pitar::start(model, mutex)`               | Starts Pitar's setup worker and returns at once     |
| Start of `PiPedalModel::Close()`         | `pitar::close()`                           | Before `Close()` takes PiPedal's mutex              |
| Start of `PiPedalModel::~PiPedalModel()` | `pitar::close()`                           | Does nothing more if Pitar is already shut down     |
| End of `FirePedalboardChanged()`         | `pitar::on_pedalboard_changed(true)`       | The pedalboard was replaced (see below)             |
| `SetPresetChanged()`                     | `pitar::on_pedalboard_changed(false)`      | Any change made in place to the current pedalboard  |
| `OnUpdateStatusChanged()`                | `pitar::on_update_status_changed(status)`  | PiPedal's update checker                            |
| `AlsaDriver` capture loop                | `pitar::audio::apply_differential_audio()` | Runs on the audio thread (see below)                |
| `AdminServer::HandleCommand()` (admin)   | `power_led_blink <speed>` command          | Runs as root in `pipedaladmind`                     |
| `AdminServer::Stop()` (admin)            | Resets the power LED                       | So the LED is restored when the admin service stops |

`FirePedalboardChanged()` runs whenever the pedalboard is replaced or reloaded: a preset or bank
is loaded, a snapshot is selected or the snapshots are edited, the web interface adds, removes or
moves a plugin, and a few less common edits (renaming the current preset or a plugin, changing a
split's type, loading a plugin preset that carries state). Pitar then discards a volume or gate
change it hasn't committed yet and puts PiPedal's audio back to the pedalboard's stored values.
`SetPresetChanged()` runs for changes made in place (a control, bypass, the input volume, a
MIDI-bound control, and Pitar's own commits). Pitar refreshes its cached board. A write to the same volume or gate control cancels its pending adjustment.

The hooks copy data, take Pitar's own locks and wake a Pitar thread; the `FirePedalboardChanged()`
hook may also send the restored values to PiPedal's audio host. They do no file, SPI, I2C or
socket input/output. A hook can wait briefly while Pitar is enabling or disabling its modules
(see _Modules and threads_). After Pitar has shut down, every hook returns at once.

## Other changes the patch makes to PiPedal

- **Differential audio.** The right capture channel (a noise "antenna") is subtracted from the
  left (guitar plus noise), and the result is written to both channels. This changes PiPedal's
  audio input for every preset.
- **`RequestShutdown()`** returns whether the admin service accepted the request.
- **Admin socket timeouts.** Admin requests can't hang. `AdminClient::WriteMessage()` waits at
  most 5 s to send and 20 s for a reply (2 s for each of these for Pitar's power LED requests),
  gives up within about a second if `pipedaladmind` stops, and starts a fresh connection after any
  failure. This applies to PiPedal's own admin requests too.
- **Fork children.** `curlExec()` (`src/Curl.cpp`) and `sysExec()`
  (`PiPedalCommon/src/SysExec.cpp`) call `_exit()`
  instead of `exit()` in the child process, so a failed `exec` can't run PiPedal's or Pitar's
  static destructors there.
- **Compiler flag.** `-mcpu=cortex-a76` is added for the whole build, so the patched tree only
  builds for a Raspberry Pi 5.
- **Version string.** `.Pitar` is appended to PiPedal's displayed version.
- **lgpio** is found in `/usr/local` and linked into PiPedal.
- **`/etc/pitar`.** A systemd-tmpfiles rule (`src/pitar.tmpfiles.conf`, installed as
  `/usr/lib/tmpfiles.d/pitar.conf`) creates `/etc/pitar`, owned by the user `pitar` with mode 0755. PiPedal's `install.sh` and its `.deb` package's `postinst` apply the rule straight away,
  and systemd applies it again at every boot, so the directory exists even if it's deleted. The
  rule names the user `pitar` (setup step 1); on a Pi without that user, systemd-tmpfiles skips
  the rule.

Every patched file gets a `PITAR_VERSION` marker comment. The patch script uses it to recognise
a file it has already patched, and refuses to patch a file marked with a different version.

## Source layout

| Directory / file          | What it does                                                                                                                               |
| ------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------ |
| `src/pitar.cpp`           | `start`, `close`, the PiPedal hooks, and the setup worker (config file, module enable/disable, retries)                                    |
| `src/worker/`             | Main worker thread: modes, screen content, low-battery shutdown, volume and gate commits                                                   |
| `src/gpio/`               | GPIO polling thread: reads the MCP3208, debounces buttons, filters the potentiometer                                                       |
| `src/epd/`                | Render thread and screens (`pitarEPD.*`); SSD1681 driver (200x200 panels only), drawing and fonts (`ssd1681/`)                             |
| `src/power/`              | MAX17048 fuel gauge (I2C)                                                                                                                  |
| `src/blink/`              | Power LED: requests go to `pipedaladmind`, which writes sysfs as root (`pitarBlinkIO.*`)                                                   |
| `src/config/`             | Config file parser                                                                                                                         |
| `src/audio/`              | Differential audio                                                                                                                         |
| `src/common/`             | `PitarModule` (module framework), lgpio wrapper, timer manager, logging, pins and config path (`pitarIOConfig.h`), version header template |
| `src/stubs/`              | Simplified PiPedal headers for the stand-alone `pitar_test` target                                                                         |
| `src/pitar.tmpfiles.conf` | The systemd-tmpfiles rule that creates `/etc/pitar`                                                                                        |
| `scripts/`                | Patch package (`patch_pipedal.py`, `patch_pipedal/`), rebuild script, font exporter                                                        |

## Modules and threads

Pitar is split into six modules. Each owns a `PitarModule` (`src/common/pitarModule.h`), which
holds the module's state (Enabled, Disabled or Indeterminate), its worker thread if it has one,
and its enable, disable and config-change functions.

| Module | Critical | Thread         | What it does                                                                                                                                                                                                                          |
| ------ | -------- | -------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Timers | yes      | Timer manager  | Runs timer callbacks: volume and gate commits, the battery poll, the low-battery countdown ticks, log throttling                                                                                                                      |
| Blink  | no       | Power LED      | Sends LED changes to `pipedaladmind`, retrying with a back-off; gives each request 2 s to be sent and 2 s to be answered                                                                                                              |
| EPD    | no       | E-paper render | Draws and refreshes the display, so a refresh (up to a few seconds) never blocks anything else; retries a failed refresh, backing off from 300 ms, and stops after 9 failures in a row (the module is then restarted once; see below) |
| Power  | no       | (none)         | Reads the MAX17048 fuel gauge                                                                                                                                                                                                         |
| GPIO   | no       | GPIO           | Polls the ADC every 25 ms and calls the button and pot handlers                                                                                                                                                                       |
| Main   | yes      | Main worker    | Builds each screen and runs the mode logic and the low-battery shutdown                                                                                                                                                               |

Modules are enabled in that order and disabled in the reverse order. On top of the module
threads, `pitar.cpp` runs one **setup worker** thread. `pitar::start()` only starts it, so
PiPedal's `Load()` doesn't wait for Pitar. The worker first starts watching `/etc/pitar`, then
loads the config file and enables the modules (or logs that Pitar is disabled), so an edit made
while PiPedal starts is never missed. After that it reloads the file when it changes, enables or
disables the modules when `pitar_enabled` changes, tells the modules about changed settings,
and retries a module that failed. If `pitar::close()` runs before the worker gets going, the
worker skips the first load.

**When a module fails.** If a module fails to enable or disable, Pitar logs it and tries again
once, a second later. A module that fails both times stays off until the next change to the
config file, or until PiPedal restarts; the rest of Pitar keeps working without it (for example,
without the fuel gauge there is no battery reading and no low-battery shutdown). If one of the
two critical modules (Timers, Main) fails twice, Pitar logs the error, disables everything and
shuts itself down. PiPedal keeps running without Pitar.

**When a module's thread stops on its own** (for example, the e-paper worker gives up after 9
failed refreshes in a row), Pitar logs `EPD worker stopped - scheduling a retry` and restarts the
module once, a second later, the same way as a failed enable. If the thread stops a second time,
Pitar logs `EPD worker stopped again - it won't be restarted until the config file is
reloaded`, and the module stays off until the next change to the config file (any edit counts)
or a PiPedal restart. For the Main module, a second stop is treated like a failed critical
module: Pitar shuts itself down.

`pitar::close()` stops the setup worker first, then disables the modules: Main, GPIO, Power,
EPD (after drawing the final screen and putting the panel into deep sleep), Blink, Timers.
Calling it again (PiPedal does, from its destructor) does nothing; `Pitar shutting down` and
`Pitar shut down` appear once per run.

lgpio starts two threads of its own when the GPIO chip is opened (its alert thread and its output
thread). Pitar doesn't use alerts (the e-paper BUSY line is polled), so both stay idle. They are
not stopped until the process exits.

Nothing in Pitar runs on PiPedal's real-time audio thread except the differential-audio loop,
which is a plain subtraction with no locks, allocation or logging.

## The lgpio wrapper

All hardware access goes through `src/modules/lgpio_wrapper.h/.cpp`, a C++20 wrapper around the
lgpio C library. It covers only what Pitar needs: SPI devices, I2C devices, and GPIO input,
output and edge interrupts ("ISRs") on a GPIO chip. Errors from lgpio become `lgpio::Error`
exceptions; misuse of the wrapper throws a standard exception. The header documents the
threading and lifetime rules.

---

# How To Set Up Pitar (Fresh Install)

## 1. Install Raspberry Pi OS Lite (64-bit)

Use Raspberry Pi Imager. Set the hostname to `pitar` and create the user `pitar`.

## 2. SSH into Pitar

```bash
ssh pitar@pitar
```

## 3. Enable SPI and disable PCIe power saving

### 3.1. Open config.txt

```bash
sudo nano /boot/firmware/config.txt
```

### 3.2. Enable SPI, with one chip-select pin on SPI0 and SPI1

```conf
dtparam=spi=on
dtoverlay=spi0-1cs
dtoverlay=spi1-1cs
```

Save with _Ctrl+O_ and exit with _Ctrl+X_.

### 3.3. Disable PCIe power saving (ASPM)

```bash
sudo nano /boot/firmware/cmdline.txt
```

Add the following to the single line, separated from the rest by a space, then save and exit:

```conf
pcie_aspm=off
```

## 4. Enable I2C

```bash
sudo raspi-config
```

Select `Interface Options`, then `I2C`, then `Yes`, `Ok` and `Finish`.

## 5. Reboot and reconnect

```bash
sudo reboot
ssh pitar@pitar
```

## 6. Build and install lgpio from source

Pitar uses lgpio built from source into `/usr/local`, not the Debian package. It is built from
commit `bcccd78` of the `master` branch; lgpio's last numbered release is much older.

Raspberry Pi OS Lite may not have the build tools yet; install them first:

```bash
sudo apt update
sudo apt install -y git build-essential
```

```bash
cd ~
rm -rf lg
git clone https://github.com/joan2937/lg.git
cd lg
git checkout bcccd782eceedc5b278b3056ea81d5fbbb89c489
make
sudo make install
sudo ldconfig
```

`sudo make install` also tries to install lgpio's Python bindings and may print an error about
them. Pitar doesn't use them; check that `/usr/local/lib/liblgpio.so` and
`/usr/local/include/lgpio.h` exist.

## 7. Get PiPedal's source

### 7.1. Install the build tools and dependencies

```bash
sudo apt update
sudo apt upgrade -y
sudo apt install -y cmake ninja-build build-essential g++ git curl
sudo apt install -y liblilv-dev libboost-dev libsystemd-dev catch libasound2-dev uuid-dev authbind libavahi-client-dev libnm-dev libicu-dev libsdbus-c++-dev libzip-dev google-perftools libgoogle-perftools-dev libpipewire-0.3-dev libbz2-dev libssl-dev librsvg2-dev
curl -fsSL https://deb.nodesource.com/setup_24.x | sudo -E bash -
sudo apt install -y nodejs
```

### 7.2. Clone PiPedal and check out v2.0.111

```bash
cd ~
git clone https://github.com/rerdavies/pipedal.git
cd pipedal
git checkout v2.0.111
git submodule update --init --recursive
./react-config
```

## 8. Patch PiPedal

The patch script needs Python 3.12 or newer.

```bash
cd ~
git clone git@github.com:Slushie7/pitar.git
python3 ~/pitar/scripts/patch_pipedal.py -patch
```

By default the script expects Pitar's sources in `~/pitar-v2/src` and PiPedal in `~/pipedal`. Both
can be given explicitly:

```bash
python3 ~/pitar/scripts/patch_pipedal.py -patch ~/pitar-v2/src ~/pipedal
```

The script first checks that every patch can be applied, and changes nothing if one can't. It
then copies Pitar's sources into `~/pipedal/src` and patches PiPedal's files. Running it again
on an already-patched tree changes nothing except recopying Pitar's sources.

If PiPedal's version (from `~/pipedal/CMakeLists.txt`) isn't the one Pitar was tested against,
the script warns and asks before patching.

Other commands:

| Command                              | What it does                                                     |
| ------------------------------------ | ---------------------------------------------------------------- |
| `-test`                              | Dry run: reports whether each patch would apply; changes nothing |
| `-lib-test`                          | Runs the patch package's own tests                               |
| `-lib-test ~/pitar-v2/src ~/pipedal` | Also runs the real patches against a temporary copy of PiPedal   |
| `-help`                              | Lists the commands                                               |

If the script reports that a file has an outdated patch version (it was patched by a different
Pitar version), restore PiPedal's sources and run it again:

```bash
cd ~/pipedal
git restore .
git clean -fd -- src/
```

If it reports that an injection site wasn't found, PiPedal's sources differ from what Pitar
expects (usually a different PiPedal release); see _Updating or Rebuilding Pitar_.

## 9. Build PiPedal

```bash
cd ~/pipedal
./init.sh
./mk.sh
```

## 10. Install PiPedal

Either install directly:

```bash
sudo ./install.sh
```

or build and install a `.deb` package:

```bash
sudo ./makePackage.sh
sudo apt install ./build/pipedal_*.deb
```

## 11. Give PiPedal access to the Pi's peripherals

```bash
sudo usermod -aG gpio,spi,i2c pipedal_d
```

| Group  | Needed for                                            |
| ------ | ----------------------------------------------------- |
| `gpio` | `/dev/gpiochip*` (e-paper control pins and BUSY)      |
| `spi`  | `/dev/spidev0.0` (e-paper) and `/dev/spidev1.0` (ADC) |
| `i2c`  | `/dev/i2c-1` (fuel gauge)                             |

## 12. Reboot

```bash
sudo reboot
```

After the reboot, `/etc/pitar` should exist and belong to `pitar` (`ls -ld /etc/pitar`). Pitar's
settings go in `/etc/pitar/config.txt` (_Pitar Configuration_); the file is optional.

## 13. Configure PiPedal

Open http://pitar in a browser, open the menu (top left) and choose _Settings_:

- Audio device: Burr-Brown from TI USB Audio CODEC, sample rate 48000, buffer size 64,
  3 buffers.
- Channel routing: input from the left channel only, output to the right channel only, no aux.

---

# Updating or Rebuilding Pitar

Use this after changing Pitar's code, or to move to a newer PiPedal release. This section builds on
the Pi. To build on a PC instead (about 2 minutes instead of 15-20), see
_Cross-Compiling on a PC_ below.

## 1. Get the latest Pitar sources

```bash
cd ~/pitar
git pull
```

## 2. Run the rebuild script

```bash
bash ~/pitar/scripts/rebuild-pitar.sh
```

**The script is destructive.** It deletes `~/pipedal/build`, reverts every change in
`~/pipedal` with `git restore .`, and deletes the untracked files under `~/pipedal/src` (the
copied Pitar sources). Don't keep your own edits in `~/pipedal`.

With `--patch-only`, the script reverts and re-applies the patches (switching release first if
you choose to) and stops there: it leaves `~/pipedal/build` alone and doesn't run `./init.sh` or
`./mk.sh`. Use it after changing only Pitar's sources, then build with `cd ~/pipedal && ./mk.sh`.
After switching to a newer release, run the script without `--patch-only`, because the old build
directory was configured for the previous release.

The script:

1. Checks that the patch script exists and (except with `--patch-only`) that lgpio is
   installed in `/usr/local`. If either is missing it stops before deleting anything. With
   `--cross` it also checks the cross-compiling setup (see _Cross-Compiling on a PC_).
2. Checks for a newer PiPedal release tag and asks whether to switch to it. The question comes
   first, so you can walk away once the build starts.
3. Deletes `~/pipedal/build` (not with `--patch-only`).
4. Reverts the previous patches and removes the copied Pitar files.
5. If you chose a newer release, checks it out and updates the submodules.
6. Applies Pitar's patches, then runs `./init.sh` and `./mk.sh` (not with `--patch-only`). With
   `--cross` it configures and builds for arm64 instead and packages the result as a `.deb`.

If anything fails after it starts switching releases (including the checkout and the
submodule update), the script prints the commands that return to the previous release.

The script does not rebuild lgpio. lgpio only needs rebuilding if you move to a different lgpio
commit (section 6 of the setup).

A newer PiPedal release may patch cleanly and still need changes to Pitar: the patch script
matches text, not versions.

## 3. Install and restart

```bash
cd ~/pipedal
sudo ./install.sh
sudo reboot
```

---

# Cross-Compiling on a PC

A full rebuild takes 15-20 minutes on the Pi. On a PC, the same patched PiPedal builds in a couple
of minutes. The PC builds a `.deb` package; the Pi only installs it.

This section assumes the PC runs **Debian 13 (trixie) on x86-64**: the same Debian release as the
Pi's Raspberry Pi OS, so the PC builds against the same library versions the Pi runs. It was tested
on Debian 13 under WSL 2 on Windows. Other distributions or Debian releases would need different
package names and may produce a package that doesn't install on the Pi.

**What the Pi still needs.** Setup steps 1-6 (OS, SPI, PCIe power saving, I2C, and lgpio built on
the Pi): the package doesn't contain lgpio. Steps 7-10 (PiPedal's source, patching, building,
installing) are replaced by this section. Steps 11-13 still apply after the first install.

## 1. Check the PC

```bash
cat /etc/debian_version   # must start with 13
uname -m                  # must be x86_64
```

On WSL, install Debian from the Microsoft Store or with `wsl --install -d Debian` (in
PowerShell), and check the version as above. Keep everything below in your Linux home directory
(`~`), not under `/mnt/c`: builds on the Windows drive are many times slower.

## 2. Install the build tools

```bash
sudo apt update
sudo apt install -y git cmake ninja-build python3 curl file ccache catch \
    crossbuild-essential-arm64 qemu-user-binfmt
curl -fsSL https://deb.nodesource.com/setup_24.x | sudo -E bash -
sudo apt install -y nodejs
```

- `crossbuild-essential-arm64` is the arm64 cross compiler (`aarch64-linux-gnu-gcc`, GCC 14, the
  same version as the Pi's).
- `qemu-user-binfmt` lets the PC run arm64 programs. PiPedal's build runs one program it builds
  (it writes the licence notices for the web interface), and that program is arm64.
- `ccache` keeps compiled files between builds, so a clean rebuild only recompiles what changed.
- `catch` and Node.js run on the PC, so they're the PC's own (x86-64) versions.

Check that arm64 programs run:

```bash
echo 'int main(){return 0;}' | aarch64-linux-gnu-gcc -x c - -o /tmp/armtest && /tmp/armtest && echo "arm64 OK"
```

## 3. Install PiPedal's libraries for arm64

Debian's multiarch support installs the arm64 versions of the libraries next to the PC's own:

```bash
sudo dpkg --add-architecture arm64
sudo apt update
sudo apt install -y liblilv-dev:arm64 libboost-dev:arm64 libsystemd-dev:arm64 \
    libasound2-dev:arm64 uuid-dev:arm64 libavahi-client-dev:arm64 libnm-dev:arm64 \
    libicu-dev:arm64 libsdbus-c++-dev:arm64 libzip-dev:arm64 libgoogle-perftools-dev:arm64 \
    libpipewire-0.3-dev:arm64 libbz2-dev:arm64 libssl-dev:arm64 librsvg2-dev:arm64 \
    libxrandr2:arm64
```

These are the development packages from setup step 7.1, for arm64. `authbind` and
`google-perftools` from that list are programs the Pi runs, so the PC doesn't need them.

`libxrandr2:arm64` isn't needed to compile anything. PiPedal ships a prebuilt ToobAmp plugin
interface (`ToobAmpUI.so`) that links against it, and packaging stops with
`cannot find library libXrandr.so.2` unless the arm64 copy is installed.

## 4. Build lgpio for arm64

PiPedal links against lgpio, so the PC needs an arm64 copy in `/usr/local`, built from the same
commit as the Pi's. If you installed an x86-64 lgpio on this PC earlier, remove it first
(`cd ~/lg && sudo make uninstall && make clean`).

```bash
cd ~
rm -rf lg
git clone https://github.com/joan2937/lg.git
cd lg
git checkout bcccd782eceedc5b278b3056ea81d5fbbb89c489
make CC=aarch64-linux-gnu-gcc CROSS_COMPILE=aarch64-linux-gnu- liblgpio.so
file liblgpio.so.1        # must say "ARM aarch64"
sudo install -m 0644 lgpio.h /usr/local/include/
sudo install -m 0755 liblgpio.so.1 /usr/local/lib/
sudo ln -sf liblgpio.so.1 /usr/local/lib/liblgpio.so
```

- `CC=` is needed: lgpio's Makefile only applies `CROSS_COMPILE` to the compiler when `CC` isn't
  already set, and make always sets it. Without `CC=`, the library comes out x86-64.
- Don't use `sudo make install` here. It would also build lgpio's daemon and docs, run the PC's
  `ldconfig` on an arm64 library, and try to install Python bindings for the PC's Python.
- This copy is only for linking on the PC. The Pi uses its own (setup step 6), and the package
  doesn't depend on it, because lgpio isn't a Debian package.

## 5. Get the sources

```bash
cd ~
git clone git@github.com:Slushie7/pitar.git
git clone https://github.com/rerdavies/pipedal.git
cd pipedal
git checkout v2.0.111
git submodule update --init --recursive
./react-config
```

The rebuild script expects them in `~/pitar` and `~/pipedal`, as on the Pi. The CMake toolchain
file that sets up the cross build is in the Pitar repository, at
`scripts/cmake/aarch64-rpi5.cmake`.

## 6. Build the package

```bash
bash ~/pitar/scripts/rebuild-pitar.sh --cross
```

The script does everything _Updating or Rebuilding Pitar_ describes, including asking about a
newer PiPedal release and deleting `~/pipedal/build` (**it's just as destructive**). Instead of
`./init.sh` and `./mk.sh`, it:

1. Checks the cross setup: the toolchain file, the cross compiler, an arm64 lgpio in
   `/usr/local`, and that arm64 programs run. If anything is missing, it stops before deleting
   anything and says which step of this section to redo.
2. Configures the build for arm64 with the toolchain file (and ccache, if installed).
3. Builds it with Ninja. Ninja shows one progress line rather than a line per file; the build
   succeeded when it reaches the last step (for example `[439/439]`) without an error.
4. Packages it with `./makePackage.sh`, and prints where the `.deb` is:
   `~/pipedal/build/pipedal_<version>_arm64.deb`.

`--cross --patch-only` re-applies the patches and stops, as on the Pi; build afterwards with
`cd ~/pipedal && cmake --build build`.

## 7. Install the package on the Pi

From the PC (replace `pipedal_<version>_arm64.deb` with the file name the script printed):

```bash
scp ~/pipedal/build/pipedal_<version>_arm64.deb pitar@pitar:~/
ssh -t pitar@pitar 'sudo apt install --reinstall ./pipedal_<version>_arm64.deb && sudo reboot'
```

- `apt` installs any libraries the package needs that the Pi doesn't have yet.
- `--reinstall` is needed because every rebuild of the same PiPedal release has the same version
  number, and without it `apt` would skip a version it thinks is already installed.
- The package installs to the same places as `sudo ./install.sh`, so it replaces a PiPedal that
  was installed that way.
- If WSL can't resolve the name `pitar`, use the Pi's IP address instead (`hostname -I` on the
  Pi shows it).

After the **first** install, do setup steps 11-13 (groups, reboot, PiPedal settings). After that,
installing a newer package keeps them.

## How the cross build works

- `scripts/cmake/aarch64-rpi5.cmake` tells CMake to use the arm64 compiler, to look for libraries
  among the `:arm64` packages, and to point `pkg-config` at them. Setting the target processor to
  `aarch64` also makes PiPedal pick its arm64 plugins and package architecture, and makes Pitar add
  `-mcpu=cortex-a76`, exactly as on the Pi.
- While packaging, CPack runs `dpkg-shlibdeps` to work out which Debian packages the binaries
  need. The script sets `DEB_HOST_ARCH=arm64` so it reads the binaries with the arm64 tools and
  looks the libraries up among the `:arm64` packages.
- The result is built from the same sources, with the same compiler version and flags, as a build
  on the Pi. It isn't byte-for-byte identical (file paths and some build details are embedded in
  the binaries), but it should behave the same.

---

# Using Pitar

Pitar is driven by three buttons and one potentiometer ("pot"), all read through the MCP3208.
The e-paper display shows the screen for the current mode.

## 1. Modes

The **Mode** button (centre) cycles through three modes.

| Mode                    | Screen                                | Left / Right buttons    | Potentiometer (Mode held)              |
| ----------------------- | ------------------------------------- | ----------------------- | -------------------------------------- |
| **Presets & Telemetry** | Preset name, battery time remaining   | Previous / next preset  | (unused)                               |
| **Input Volume**        | Dial showing PiPedal's input volume   | Nudge by -0.1 / +0.1 dB | Sets the volume across -30 to +30 dB   |
| **Noise Gate**          | Dial showing the noise gate threshold | Nudge by -0.1 / +0.1 dB | Sets the threshold across -120 to 0 dB |

Pitar always starts in Presets & Telemetry mode.

## 2. Buttons

All three buttons act when they are released, not when they are pressed. Buttons are polled
every 25 ms. A press must be sampled and last at least 25 ms from the first high sample to the first low sample, so a quick tap may not register. A release must also be seen on two polls in a row, so a button acts 25 to 50
ms after it's let go, and a contact that drops out for a moment while the button is held doesn't
count as a release.

### 2.1. Mode (centre)

- **Short press** (under 1 second): go to the next mode, wrapping around.
- **Press and hold** (1 second or longer): unlocks the pot for as long as the button is held
  (section 3). With the default pot setting, releasing a long press keeps the current mode. With `analog_needs_mode_held=false`, releasing Mode advances even after a long press.

### 2.2. Left and Right

What these do depends on the mode (table above). Each press acts once, on release; holding a
button does not repeat.

Nudges reach further than the pot: input volume from -60 to +30 dB (-60 dB is PiPedal's mute),
noise gate from -120 to 0 dB. The dial displays one decimal place.

### 2.3. Left + Right together

Pressing both buttons disables the automatic low-battery shutdown until PiPedal restarts. Press
both, then let go (holding them does nothing until one is released): the action happens when the first of the two is released while the other is
still down, and neither button's normal action fires. The screen shows
`Auto Low-Battery Shutdown Disabled` for three seconds.

- **Held while PiPedal starts** (or while Pitar is turned back on with `pitar_enabled`):
  low-battery shutdown is disabled from the outset.
- **Pressed at any time**: disables it, and cancels a countdown that is running.

It can't be re-enabled without restarting PiPedal.

## 3. Potentiometer

The pot is ignored unless the **Mode** button is held down:

1. Press and hold **Mode** for at least one second.
2. Keep holding it and turn the pot.
3. Release **Mode**.

The pot jumps the value straight to its position (there is no "pick-up" of the current value).
The pot's full travel covers -30 to +30 dB for input volume (0 dB at the centre) and -120 to
0 dB for the noise gate, so small movements make large changes; use Left/Right for fine
adjustment. A new pot reading is only accepted after several identical readings in a row, so
the value follows the pot once it stops moving.

### 3.1. How changes are applied

Turning the pot or nudging previews the new value in PiPedal at once, so you hear it straight
away. The value is committed to the current pedalboard 500 ms after the last change.

While a change is waiting to be committed, the dial is redrawn with fast partial e-paper
refreshes. At most five partial refreshes happen in a row before a full refresh (a visible
flash), and the committed value is always drawn with a full refresh.

If the pedalboard is replaced within those 500 ms - you switch presets or banks, select a
snapshot, add, remove or move a plugin in the web interface, or make one of the other edits
listed under _Hooks_ - the pending change is discarded and PiPedal goes back to the
pedalboard's stored value. A later web edit to the same setting takes effect immediately
and cancels that setting's pending commit, even when the edit restores the stored value.
Edits to other controls preserve the pending adjustment.

Committed changes mark the preset as modified. PiPedal keeps the modified pedalboard across a
clean shutdown, but switching presets discards it; save the preset from the web interface to
keep the change.

Values outside the dial's range (an input volume below -30 dB) leave the pointer at the end of
the dial; the number underneath shows the real value.

### 3.2. Noise gate availability

Noise Gate mode needs an **enabled TooB Noise Gate** plugin in the current pedalboard, found by
plugin name; the first one is used. Without one, the screen shows `TooB Noise Gate Not Found`
and the controls do nothing.

## 4. Screens

### 4.1. Presets & Telemetry

- **Header**: PiPedal's version and a battery icon filled to the charge level. The icon shows
  `?` when the charge can't be read, a lightning bolt while charging, and `!` at 25% or below.
- **Body**: the preset name and the battery line.

Preset names longer than 20 characters are cut to 20 and end in `...`. Characters outside
plain ASCII are drawn as `?` (one per byte, so an accented letter shows as `??`).

| Battery line      | Meaning                                                                   |
| ----------------- | ------------------------------------------------------------------------- |
| `Battery: 3h 12m` | Estimated time left at the current discharge rate                         |
| `Battery: 45m`    | Less than an hour left                                                    |
| `Battery: > 99h`  | More than 99 hours, or the gauge reports no charge or discharge right now |
| `Charging`        | The MAX17048 reports a positive charge rate                               |
| `Battery: ?`      | The fuel gauge can't be read                                              |

The battery is read every 15 seconds.

### 4.2. Dial screens

Input Volume and Noise Gate show the parameter name, a dial, and the value in dB.

### 4.3. Alerts

Alerts replace the screen for three seconds, then the previous screen returns. Up to five can
queue. Buttons keep working while an alert is shown. Pitar shows an alert:

- when the low-battery shutdown is disabled (`Auto Low-Battery Shutdown Disabled`);
- when PiPedal reports a new release (`PiPedal 2.0.112 is out. Rebuild Pitar to update.`),
  once per version while PiPedal runs. Pitar follows PiPedal's update setting: it reports the
  release that setting asks about (release only, release or beta, or development builds), and
  nothing when update checks are disabled. Don't install the release with PiPedal's own update
  button: that replaces the patched build with stock PiPedal, and Pitar with it. Rebuild Pitar
  against the new release instead (_Updating or Rebuilding Pitar_);
- when a low-battery shutdown fails (`Low-Battery Shutdown Failed!`, followed in the same alert
  by `Auto Low-Battery Shutdown Disabled`).

## 5. Low-battery shutdown

When the charge drops to `low_bat_shutdown_threshold` (10% by default), Pitar starts a
countdown:

1. The screen shows `LOW BATTERY`, `Shutdown in N s...`, a large battery icon and
   `Left+Right to Cancel`, updated every 15 seconds from the start of the countdown.
2. The power LED blinks at a medium rate, faster in the last 30 seconds.
3. When the grace period (`shutdown_grace_period_s`, 120 seconds by default) ends, Pitar asks
   PiPedal's admin service to power the Pi off and shows `Shutdown Imminent`. As
   PiPedal stops, the screen is left showing `Please Recharge` and a battery icon.

Changing `shutdown_grace_period_s` during a countdown immediately recalculates the deadline from the original start. Lengthening it adds time. If the new deadline has already passed, the countdown expires immediately, subject to the usual battery and cancellation checks.

A countdown doesn't start while the fuel gauge reports the battery charging, and one that is
running is cancelled when charging starts. Turning Pitar off with `pitar_enabled=false` during a
countdown stops the countdown and resets the power LED. It's also cancelled by Left + Right, by setting
`enable_low_bat_shutdown=false` in the config file, or when the charge recovers to at least two
points above the threshold (12% with the default). The margin stops a reading that hovers around the
threshold from starting and cancelling the countdown over and over. A fuel gauge that stops
responding during a countdown does not cancel it.

If the power-off request fails, Pitar tries once more a second later. If that also fails, or if
the Pi is still running 30 seconds after the request was accepted, Pitar shows
`Low-Battery Shutdown Failed!`, disables the low-battery shutdown until PiPedal restarts, and
returns to the mode it was in. Shut the Pi down yourself when you see this.

To turn the feature off, set `enable_low_bat_shutdown=false` (see _Pitar Configuration_).

## 6. Powering down

Use the Raspberry Pi's power button. It stops PiPedal cleanly, and Pitar's shutdown draws the
final screen (blank, or `Please Recharge` after a low-battery shutdown), puts the display into
deep sleep and closes the SPI and I2C devices. Pitar sends nothing more to `pipedaladmind` once
its shutdown has started; `pipedaladmind` resets the power LED when it stops. Pulling the battery without shutting down risks corrupting the SSD.

## 7. Logs

Pitar writes to PiPedal's log. Every line starts with `Pitar`; errors also give the source
file, line and function.

```bash
journalctl -u pipedald -b | grep Pitar      # Pitar itself
journalctl -u pipedaladmind -b | grep Pitar # power LED control
```

Warnings and errors that repeat are logged once, then summarised as
`(repeated N more times in the last 5s)`. The interval doubles each time, up to 60 seconds, for
as long as the message keeps repeating. Info messages are not throttled.

Debug output (`PITAR_DEBUG`) is only compiled into the stand-alone `pitar_test` program, never
into PiPedal.

If a feature is missing after startup, look for a line like `Failed to enable EPD module (...)`.
Pitar retries a failed module once, a second later, and logs
`Second attempt to enable EPD module failed (...)` if that fails too; the module then stays off
until the next config file change or a PiPedal restart (see _Modules and threads_). The usual
causes are SPI or I2C not being enabled (steps 3 and 4 of the setup), lgpio missing (step 6), or
`pipedal_d` not being in the groups in step 11. A line containing `(CRITICAL)` followed by
`FATAL ERROR` means the Timers or Main module failed twice and Pitar shut itself down.

If the power LED looks wrong, look for `Failed to send power LED config to pipedaladmind (...)`.
Each LED request gives `pipedaladmind` 2 seconds to take the request and 2 seconds to answer
(PiPedal's own admin requests keep their 5 and 20 seconds), so a stuck admin service can't hold up
PiPedal's shutdown.

---

# Pitar Configuration

Settings are read from `/etc/pitar/config.txt`. The file is optional: without it, every setting
has its default. `/etc/pitar` is created for you (owned by `pitar`, see _Other changes the patch
makes to PiPedal_), so the `pitar` user can edit the file without `sudo`:

```bash
nano /etc/pitar/config.txt
```

**Changes apply as soon as the file is saved**, with no restart: Pitar watches `/etc/pitar` and
reloads the file about 0.1 s after the last write. Deleting the file puts every setting back to
its default. Each loaded setting is logged (`Pitar: low_bat_shutdown_threshold = 15`).

If `/etc/pitar` is missing when PiPedal starts, Pitar logs
`Failed to start config file monitor (...)`, uses the defaults, and doesn't watch for changes
until PiPedal restarts. To recreate the directory without rebooting:

```bash
sudo systemd-tmpfiles --create /usr/lib/tmpfiles.d/pitar.conf
```

Pitar doesn't notice `/etc/pitar` being deleted and recreated while it runs; restart PiPedal
afterwards (`sudo systemctl restart pipedald`).

One setting per line:

```conf
setting=value # anything after a # is ignored
```

Spaces around the `=` are allowed, and so are Windows (CRLF) line endings. To put a literal `#`
or `=` in a name or value, write `\#` or `\=`. Booleans accept
`true`/`false`, `yes`/`no` or `1`/`0` in any letter case. Integers are whole numbers in decimal,
or in hexadecimal or binary with a `0x` or `0b` prefix; a leading `-` is allowed, but not a
leading `+`. Decimals and scientific notation such as `1e2` are rejected. An unknown setting name
is logged as a warning and skipped. If a setting appears twice, the last valid one wins.

A bad line is skipped and the rest of the file still applies. A line without `=`, or a value
that can't be parsed or is out of range, is logged as an error (`Config error on line N (...) -
skipping it`, quoting the value as written) and that setting keeps its default, or the value
from an earlier valid line for the same setting. If the file exists but can't be read at all, every setting uses its default.

| Setting                      | Default | Meaning                                                                                                                  |
| ---------------------------- | ------- | ------------------------------------------------------------------------------------------------------------------------ |
| `pitar_enabled`              | `true`  | `false` turns every Pitar module off; `true` turns them back on. The file is still watched while Pitar is off            |
| `enable_low_bat_shutdown`    | `true`  | `false` disables the automatic low-battery shutdown, and cancels a countdown that's running                              |
| `low_bat_shutdown_threshold` | `10`    | Charge (0-100%) at or below which the countdown starts                                                                   |
| `shutdown_grace_period_s`    | `120`   | Seconds (0 or more) from the start of the countdown to the power-off                                                     |
| `analog_ignore_low_bits`     | `4`     | Number of low bits (0-11) discarded from ADC reads; more bits, less pot noise                                            |
| `analog_consec_readings`     | `3`     | Number of consecutive equal ADC readings needed for a "good" pot read (0-25; each reading takes 25 ms, so 25 is 0.625 s) |
| `analog_needs_mode_held`     | `true`  | Whether the Mode button must be held to commit pot values                                                                |

Turning Pitar off and on with `pitar_enabled` doesn't reset a low-battery shutdown disabled with
Left + Right; only a PiPedal restart does.

---

# Development

## Building without PiPedal

`src/CMakeLists.txt` builds `pitar_test`, which runs Pitar against simplified PiPedal headers in
`src/stubs`. It stops the PiPedal services, runs Pitar on the real hardware until Ctrl+C, then
restarts the services. It is built in Debug with `PITAR_DEBUG` defined.

```bash
mkdir -p ~/pitar/build && cd ~/pitar/build
cmake ../src
cmake --build .
./pitar_test
```

On a PC set up for cross-compiling (see _Cross-Compiling on a PC_), the same program builds for
the Pi with the toolchain file; copy `pitar_test` to the Pi to run it:

```bash
cmake -S ~/pitar-v2/src -B ~/pitar/build/arm64 -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE=$HOME/pitar/scripts/cmake/aarch64-rpi5.cmake
cmake --build ~/pitar/build/arm64
scp ~/pitar/build/arm64/pitar_test pitar@pitar:~/
```

The stubs are simpler than PiPedal's real headers and can hide build errors, so always build
inside PiPedal as well. PiPedal compiles Pitar with its release flags
(`-O3 -ffast-math -DNDEBUG`); `pitar_test` does not.

## Fonts

`src/epd/ssd1681/fonts.h` and `fonts.cpp` are generated by `scripts/export_font.py` (Pillow)
from `NotoSans-Regular.ttf`. The script reads the font from, and writes both files to, the
current directory; copy them into `src/epd/ssd1681/` afterwards. Don't edit them by hand.

## Tests

- `python3 scripts/patch_pipedal.py -lib-test ~/pitar-v2/src ~/pipedal` tests the patch package and
  runs the patches against a temporary copy of PiPedal (see _Patch PiPedal_).
- The review test harness (`pitar-harness`) builds Pitar's sources against fake lgpio and a fake
  PiPedal model and runs named scenarios; see its `HARNESS_README.md`.
