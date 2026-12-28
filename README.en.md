# Linux driver for MacroSilicon USB display adapters (MS912x)

**[Leia em português](README.md)** | **English**

Kernel driver (DRM/KMS) for USB → VGA/HDMI adapters with a **MacroSilicon MS912x** chip,
installed through **DKMS** (rebuilt automatically when the kernel updates).

This repository is a **fork** of [rhgndf/ms912x](https://github.com/rhgndf/ms912x), the original
reverse-engineered driver. The original works, but in my setup (X11 + AMD GPU, USB 2.0 adapter
with VGA output) it stalled the whole desktop, made the cursor stutter and came back with a broken
picture after unplugging and replugging the cable. This fork fixes that. The changes are explained
below.

---

## What this fork changes compared to the original

| Problem in the original | Cause | What this fork does | Commit |
|---|---|---|---|
| Cursor and **every screen** froze while the USB monitor updated | Each update converted the image and **waited up to 10 ms on USB inside Xorg**. If the buffer was busy, the damage was dropped and the screen kept stale parts | Keeps a shadow copy of the screen, sends **only what really changed**, and runs USB in its own worker. Xorg never waits and nothing is dropped (based on PR [#45](https://github.com/rhgndf/ms912x/pull/45) by d093w1z) | `a4391b8` |
| Desktop froze ~1.5 s on every monitor probe | The EDID was read one byte per request (~6 ms each) inside Xorg, and an invalid EDID was read again and again | The driver polls HPD itself and reads the EDID in the background, four bytes per request, with a cache (based on PR [#46](https://github.com/rhgndf/ms912x/pull/46) by brainrom) | `613ff1d` |
| Idle Xorg at ~80% CPU | When another GPU renders the screen (reverse PRIME), the framebuffer lives in *write-combined* video memory, and reading it with plain `memcpy` took **~30 ms per frame** | Reads it with `drm_memcpy_from_wc()`, made for that kind of memory: **~30 ms → ~1 ms** per frame, idle Xorg at ~15% | `93fd9d0` |
| Does not build on kernel 7.2+ | Linux 7.2 renamed `drm_atomic_state` to `drm_atomic_commit` | Picks the right type from the kernel version, so DKMS keeps working after kernel updates | `5202575` |
| Duplicated, fragile install | The old script copied the `.ko` by hand **and** installed it through DKMS, and copied the whole folder to `/usr/src` | New install/uninstall scripts, DKMS only, removing old versions. The build uses the same compiler the kernel was built with | `042b421`, `8a7b3d9` |
| After replugging the cable, the monitor came back **with part of the picture black** | A mode set is several USB requests, and the background HPD/EDID reads were interleaved with that sequence | The mode set sequence now runs without interruption (`seq_lock`) | `8d12ac0` |
| After replugging, the VGA monitor sometimes came back as **"HDMI"**, and the desktop lost the screen layout | Right after power-up the chip reports "HDMI" until it detects the monitor (up to ~4 s) | The output is always called VGA-1. When the chip changes from HDMI to VGA, the driver sets the mode again | `8d12ac0`, `2b3d29d` |
| Xorg could **crash** when the adapter was unplugged, and KDE Plasma 5 could not switch on a screen that was plugged in after login | The graphics card came and went with the adapter | The card exists from boot, and plugging in the adapter only connects a monitor to it. An adapter that is back within 3 seconds is not reported as gone | `2b3d29d`, `f71afb7` |
| After a failed USB request the picture could stay wrong until the adapter was replugged | Requests were not repeated, and nothing set the adapter up again | Failed requests are repeated. If that does not help, the driver sets the adapter up again. One that does not answer is reported as disconnected, so the desktop does not keep waiting for it | `77617a2`, `2b3d29d` |
| The mouse pointer could flicker on **all** screens | The driver had no pointer of its own, so Xorg drew it in software on the screens of every graphics card | The driver adds the pointer to the picture | `b6f4080` |
| VGA adapters could send a TV signal to a monitor without an EDID | The chip can report a TV output then | The driver uses VGA instead, and the `port_type` option chooses the output by hand | `b8b3228` |
| Did not build on kernels before 6.17 | Newer kernel functions | Builds on 6.8 and later | `afe9af5` |

Tested on: Linux Mint 22.3 (kernel 7.0), Cinnamon on X11, AMD Ryzen 5700G (Radeon Vega),
`534d:6021` adapter (USB 2.0, VGA output) with a 1920×1080 monitor, next to two monitors on the
GPU itself.

The changes from `77617a2` on were tested on Ubuntu 24.04 (kernel 6.8), KDE Plasma 5.27 on X11, Intel
Iris Xe, with a `534d:6021` adapter that has a VGA socket but reports HDMI, and in virtual machines
with kernels 6.8, 7.0 and 7.3. Kernel 7.3 and the last small fixes, for rare cases, only ran with an
emulated adapter.

---

## Supported devices

| USB ID (`lsusb`) | USB | Device |
|---|---|---|
| `534d:6021` | 2.0 | MacroSilicon VGA/HDMI Display Adapter (the one tested here) |
| `534d:0821` | 2.0 | MacroSilicon Display Adapter |
| `345f:9132`, `345f:9133`, `345f:9135` | 3.0 | MacroSilicon MS913x Display Adapter |

---

## Installation

### 1. Dependencies

Debian, Ubuntu, Linux Mint and derivatives:

```bash
sudo apt install -y build-essential dkms linux-headers-$(uname -r)
```

Fedora: `sudo dnf install -y gcc make kernel-devel dkms`. Arch: `sudo pacman -S --needed base-devel linux-headers dkms`.

### 2. Download and install

```bash
git clone https://github.com/Davicjc/MacroSilicon-USBDisplay_Adapters-MS912.git
cd MacroSilicon-USBDisplay_Adapters-MS912
sudo bash instalar.sh
```

The script removes old versions, installs through DKMS and makes the driver load at boot.
**Reboot afterwards.** (The scripts print their messages in Portuguese.)

### 3. Resolution

If the monitor does not report its resolutions (common with VGA, see below), pick the right
resolution once in your desktop's display settings. The desktop remembers it.

### 4. Only if the screen stays black

The driver uses the output that the chip reports. This chooses VGA by hand (5 is HDMI, -1 is
automatic again once the adapter was unplugged for 5 seconds):

```bash
echo 2 | sudo tee /sys/module/ms912x/parameters/port_type
```

To keep it, put `options ms912x port_type=2` into `/etc/modprobe.d/ms912x.conf`. Some adapters with
a VGA socket report HDMI and have a converter inside: these need HDMI and stay black with 2.

---

## Uninstall

```bash
sudo bash desinstalar.sh
```

---

## Known limitations and warnings

- **USB 2.0 (`534d:6021`)**: about 31 MB/s. Text, windows and the cursor are smooth because only
  the changed area is sent. Full-screen changes (full-screen 1920×1080 video) run at ~7 frames per
  second. That is the physical limit of the port.
- **One adapter at a time**: with two of them, the driver uses the one that was plugged in last.
- **The screen can stay in the desktop without a monitor**: some adapters always report one. Unplug
  the adapter, not only the monitor.
- **No text console** on the USB monitor, only the desktop.
- **VGA without EDID**: if the monitor or the VGA cable does not provide an EDID, the driver offers
  the standard modes (up to 1920×1200) and the desktop starts at 1024×768.
- **X11 with an AMD GPU (amdgpu): do not turn TearFree off.** With `Option "TearFree" "off"`, the
  USB monitor comes back with its top part black when it is replugged during a session. Keep the
  default ("auto").
- **Driver "CD"**: the first time a driver talks to it, the adapter hides its storage partition
  (with the Windows/macOS/Android installers) and re-enumerates on USB by itself. This is factory
  behaviour and only happens once.
- **`module verification failed ... tainting kernel` at boot**: DKMS signs the driver, but the
  kernel only trusts that key with Secure Boot on and the key enrolled on that PC
  (`mokutil --import`). With Secure Boot off, the driver works normally and the kernel is only
  marked as "tainted". The same happens with any out-of-tree driver, such as VirtualBox.

---

## For developers

- `insmod.sh` builds and loads the driver from this folder without installing it. For testing
  only; it is gone after a reboot. Log out first, because the desktop uses the driver's card even
  without the adapter.
- `re_notes/` holds the original author's reverse-engineering notes and scripts: how the USB
  commands, registers and image format were found.
- Code comments (`*.c`, `*.h`) stay in English, following the Linux kernel and the original
  project, so the changes remain easy to compare with it.

---

## Credits and license

- [rhgndf](https://github.com/rhgndf/ms912x): original driver and reverse engineering.
- [d093w1z](https://github.com/d093w1z): asynchronous sending with a shadow copy (PR #45).
- [brainrom](https://github.com/brainrom): background HPD and EDID (PR #46).
- Davi Castro: this fork, the WC-optimized read, reliable replug, kernel 7.2+ compatibility and
  the DKMS install.
- [q494](https://github.com/q494): the card that exists from boot, recovery after USB errors, the
  mouse pointer, the `port_type` option and support for kernels 6.8 to 6.16.

GPL-2.0, same as the original (see `LICENSE`).
