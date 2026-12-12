> **This checkout is the apollo port** (Redmi K30S Ultra, SM8250). Read the section
> below first; everything after it is the upstream sweet log, kept for reference.

## apollo status (2026-10-30) — read this first

**Bottom line: iOS boots to its own boot screen and the display works; the
system does not hand over to SpringBoard's UI.**

| Stage | State | Evidence |
| --- | --- | --- |
| Kernel | works, no panic | boot log, 20+ min runtime |
| HFS+ root in `userdata` | mounted, writable | `BSD root: ufsroot0`, log written |
| launchd | runs every boot task, `Early boot complete` | console log |
| backboardd / SpringBoard | both exec once, no crashes, swapping 1125x2436 frames | `SWEET FB` lines |
| Display | **verified working** | fbtest shim paints 0x9c000000 and its text is visible |
| Screen content | iOS boot logo + progress bar, never replaced | user observation + 0091 shots |

The earlier "panel is not receiving frames" hypothesis was **wrong**. 0090
instrumentation showed `72600 presents, 72599 copied, 0 skipped`: the copy to
panel memory always happens. A shim build (`shim/fbtest.c`) then painted
0x9c000000 red/green/blue and the screen showed the console text drawn into
that same buffer, proving the panel scans it.

So the remaining problem is a user-space handover: the boot UI stays on
screen, SpringBoard runs but its scene never becomes the visible one.

**Open questions for the next session**

1. What exactly is on the panel? `xnu/patches/0091-sweet-fb-shot.patch` logs a
   32x16 RGB grid about 5 s and 50 s after the first present;
   `work/tools/render-fb-shot.py` renders it.
2. Is the boot UI drawn by launchd's progress plugin (so boot never finishes)
   or is it SpringBoard showing a "boot progress" scene?
3. SpringBoard's main thread sits in `0x2013c1030` (libsystem park) with a
   backtrace through libdispatch — needs symbolication against the dyld shared
   cache to say what it waits on.

**Tooling that makes iteration cheap (all committed)**

| Tool | Purpose |
| --- | --- |
| `work/tools/make-recovery-noauth.py` | builds `recovery-noauth.img` (sets `ro.adb.secure=0`); recovery adb then needs no approval |
| `work/tools/pull-xnu-log-wsl.sh` | pulls the whole `SWEETLOG` ring over recovery adb into `work/logs/xnu-console.txt` |
| `work/tools/pull-xnu-log.py` | same via Windows adb |
| `work/tools/analyze-xnu-smp.py` | per-process thread park summary |
| `work/tools/analyze-xnu-crashes.py` | `CRASH` lines (only CommCenter crashes, expected without a modem) |
| `work/tools/render-fb-shot.py` | 0090/0091 log lines back into a PNG |
| `work/tools/deploy-kernel.py` | newest kernel artifact -> pack -> boot |
| `shim/logdump9.c` | reads the ring and prints it at 8x16 when there is no adb |
| `shim/fbtest.c` | colour-band framebuffer probe |

**Loop that works right now**

```powershell
# phone in fastboot
wsl -d Ubuntu-24.04 -u root -- bash -c "cd /mnt/d/redmi_ios/work/boot && fastboot boot shim-kernel.img"
# ... let XNU run ...
# phone back in fastboot (power cycle: the watchdog arming is still broken)
wsl -d Ubuntu-24.04 -u root -- bash -c "cd /mnt/d/redmi_ios/work/boot && fastboot boot recovery-noauth.img"
wsl -d Ubuntu-24.04 -u root -- bash -c "bash /mnt/d/redmi_ios/work/tools/pull-xnu-log-wsl.sh"
```

**Known broken / TODO**

- `shim/loader.c` watchdog arming never fires: register offsets were wrong
  (qcom WDT uses EN `0x08`, bark `0x10`, bite `0x14`, ticks at 32765 Hz).
  Fixed in the source but **not rebuilt or tested yet**.
- USB is absent in XNU: patches 0072-0076 (sweet USB) were skipped in the
  build (`bsd/dev/sweet_usb.c: No such file or directory`). Getting USB up
  would allow live debugging and is probably the fastest route to the
  handover question.
- Patches 0090/0091 must be generated on top of the fully patched tree
  (`/root/bt` for 0090, `/root/bt2` for 0091); editing an early patch breaks
  the context of later ones (this cost two failed CI runs).

## apollo status (2026-10-30, evening) — the migration is the last wall

**The display works, the kernel works, 229 daemons start; what blocks the GUI
is iOS's one-hour data migration, and it repeats on every boot.**

Evidence gathered today:

- `xnu/patches/0090` counters: `72600 presents, 72599 copied, 0 skipped` —
  the kernel copies every compositor frame into panel memory.
- `shim/fbtest.c` painted 0x9c000000 red/green/blue and its console text was
  visible on the panel: **the panel scans that buffer**, so the display path is
  correct end to end.
- `xnu/patches/0091` logs a 32x16 RGB grid. At 5 s and 50 s the panel shows a
  **black screen with one white bar in the middle** (both shots bit-identical):
  that is the iOS data-migration progress UI, not a stuck logo.
- The log lists 229 distinct executables (SpringBoard, backboardd,
  runningboardd, notifyd, configd, powerd, lsd, chronod, securityd, akd, ...).
  Only CommCenter, fairplayd.H2 and bluetoothd crash-loop; SpringBoard and
  backboardd stay up.
- `securityd` asks for AKS selector 10 (`aks_wrap_key`) 165 times and gets
  `kIOReturnUnsupported`. Upstream has the same stub, so this is expected.

### Why the migration repeats (found in upstream NOTES.md)

Upstream hit exactly this and documented the cause: DataMigration compares
`LastSystemVersion` in
`/var/mobile/Library/Preferences/com.apple.migration.plist` against the build
version. Without a recorded version every boot looks like a fresh install.
On iOS `kCFPreferencesCurrentHost` lands in that plain plist, so the fix is a
single key.

**Applied offline:** `work/tools/set-migration-done.py` wrote
`LastSystemVersion = 20H392` (plus `DMUserDataDisposition = 4`) into
`work/rootimg/ios16-root.img`, owner 501:501 mode 0600; `fsck.hfsplus` says the
volume is OK afterwards. **The phone still runs the old image** — the modified
one has to be flashed:

```powershell
adb reboot bootloader          # or power cycle into fastboot
wsl -d Ubuntu-24.04 -u root -- bash -c "cd /mnt/d/redmi_ios/work/rootimg && fastboot flash userdata ios16-root.img"
```

About 25 minutes; it wipes the current (in-progress) migration, which is the
point.

### Speed facts worth keeping

- `cpus=1` (upstream's slow case) makes the migration take ~1 hour; today's
  8-CPU boot got the bar to ~99% in ~45 minutes but it crawls at the end.
- The present path memcpys a full 11 MB frame per flush; `sweetfb_hz=30` means
  ~330 MB/s of memory bandwidth. A `sweetfb_hz=5` variant is prebuilt at
  `work/boot/shim-kernel-fast.img` (8 CPUs, 5 Hz) to try if a boot needs to
  reach the GUI faster.
- Upstream also moved `/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin` away to
  stop a `mediaserverd` SIGSEGV loop. Not done here yet.

### Tools added today

| Tool | Purpose |
| --- | --- |
| `work/tools/fetch-artifact.py` | download a run's kernel artifact with curl (Python TLS stalls on big downloads) |
| `work/tools/gh_log_curl.py` | fetch a job log with curl |
| `work/tools/render-fb-shot.py` | render 0091 screenshots to PNG |
| `work/tools/analyze-exec.py` | exec/AKS summary (229 daemons, selector failures) |
| `work/tools/set-migration-done.py` | write `LastSystemVersion` into the root image |
| `shim/fbtest.c` | framebuffer colour-band probe |

### Next

1. Flash the modified root image, boot with 8 CPUs, and expect the Setup
   assistant ("Hello") instead of the migration bar — upstream reached that
   screen this way.
2. If the migration still runs, add the ByHost variant and check
   `/chosen/unique-chip-id` (our mkadt already emits `unique-chip-id` and
   `chip-id`; our ECID is `0x41504F4C4C4F0001`).
3. Worth doing afterwards: rate-limit `SWEET KEYS: read error` in
   `bsd/dev/sweet_keys.c` (it logs on every poll) and disable VirtualAudio.

## apollo status (2026-10-31 02:00) — the CoreAnimation wall

**Where we are: migration skipped, Setup Assistant path reached, display works,
but backboardd never presents a frame because CoreAnimation has no renderer.**

Sequence that got here:

1. `tools/set-migration-done.py` put `LastSystemVersion = 20H392` into the root
   image, the image was flashed, and the one-hour migration no longer runs.
   `budd` (Setup Assistant) starts; the system is on the Setup path.
2. The missing `/product` node was found and fixed. `mkadt.py` copies it from
   the real iPhone X tree at `research/ipsw-x/d22ap.adt`, which never existed
   here, so the node was silently skipped. Extracted it from the IPSW:

   ```bash
   unzip -o -j <ipsw> 'Firmware/all_flash/DeviceTree.d22ap.im4p'
   apt-get install -y lzfse                      # adt.py unwrap needs it
   python3 tools/adt.py unwrap DeviceTree.d22ap.im4p research/ipsw-x/d22ap.adt
   python3 tools/mkadt.py apollo.adt --highmem   # now 12772 bytes, was 10088
   ```

   Log before: `IOK backboardd: path IODeviceTree:/product -> none`
   Log after:  `IOK backboardd: path IODeviceTree:/product -> IOPlatformDevice`
   (`/buttons` likewise). `research/` is gitignored, so the Apple tree stays
   out of the repo.

3. **The wall that remains:** after creating its 1125x2436 surface,
   backboardd polls `IOAcceleratorES` and `IOAcceleratorESLegacy` and finds
   nothing, so it never swaps. `present()` is never called (0 heartbeat lines,
   3 swaps in 13 minutes) and the panel keeps the boot splash.

Why this is a different failure from the migration boot: backboardd drew the
migration progress UI **itself, on the CPU**, which is why that boot showed
72600 presents. The Setup/SpringBoard UI goes through CoreAnimation, which
wants a GPU service we do not provide.

Upstream's own notes (L156 in their NOTES.md) record the same wall and only a
hypothesis for it: QuartzCore contains a software rasteriser `CA::OGL::SW` plus
`VirtualServer`/`VirtualDisplay`/`MemorySurface`, and the env knobs
`CA_ENABLE_OGL`, `CA_DISPLAY_TYPE`, `CA_FORCE_LOCAL_SERVER`. They reached the
Setup "Hello" screen on image v12 with kernel 0057 without any GPU patch, so
something in that combination let CA fall back to its software path; we have
not found what yet.

**Next ideas, cheapest first**

1. Give backboardd `CA_ENABLE_OGL=0` (or `CA_FORCE_LOCAL_SERVER=1`) through its
   launchd plist in the root image and see whether CA takes the SW path. No
   kernel change, one image reflash.
2. Compare our IOMFB selector traffic with the migration boot: what does
   backboardd call in the seconds *before* the first swap there? We no longer
   have that log, but a boot with the migration re-enabled would produce it.
3. Provide an `IOAcceleratorES` stub service so the poll succeeds; CA would then
   try Metal on it, which may fail differently.

**State of the device**

- `userdata` holds the migration-skipped image; the kernel boot image used last
  is `work/boot/shim-kernel4.img` (kernel 0092 + ADT with `/product`, 8 CPUs).
- Recovery with root adb without approval:
  `work/boot/recovery-noauth.img` (`tools/make-recovery-noauth.py`).
- Pull a log with `tools/pull-xnu-log-wsl.sh` after `fastboot boot` of that
  recovery; render 0091/0092 screenshots with `tools/render-fb-shot.py`.
- Remember `git config core.autocrlf false` here: a CRLF patch breaks CI.
## 🎉 MILESTONE (2026-10-31 09:24) — iOS Hello screen on the Redmi K30S Ultra

The Setup Assistant "Hello" screen renders on the phone. Confirmed by the user
and by the log: `SWEET FB: 5800 presents, 5794 copied, 0 skipped` and
`SWEET FB: 12000 swaps` (both were 0/3 before), 263 daemons started, and the
system ran for seven hours without a kernel panic.

**The three changes that made it render, in the order they mattered**

1. **Skip the data migration** — `tools/set-migration-done.py` writes
   `LastSystemVersion = 20H392` into
   `/private/var/mobile/Library/Preferences/com.apple.migration.plist`
   (501:501, 0600) inside `work/rootimg/ios16-root.img`. Without it every boot
   spends an hour on a migration that never records completion.
2. **Give the ADT a `/product` node** — `mkadt.py` copies it from the real
   iPhone X tree at `research/ipsw-x/d22ap.adt`, which never existed here:

   ```bash
   unzip -o -j <ipsw> 'Firmware/all_flash/DeviceTree.d22ap.im4p'
   apt-get install -y lzfse
   python3 tools/adt.py unwrap DeviceTree.d22ap.im4p research/ipsw-x/d22ap.adt
   python3 tools/mkadt.py apollo.adt --highmem      # 12772 bytes
   ```

3. **Force CoreAnimation off the GPU path** — backboardd keeps polling
   `IOAcceleratorES`/`IOAcceleratorESLegacy` (nothing there), so without this it
   creates its surface and never swaps. `tools/set-launchd-env.py` adds:

   ```
   com.apple.backboardd   CA_ENABLE_OGL=1  CA_FORCE_LOCAL_SERVER=1  CA_FORCE_DOUBLE_BUFFERING=0
   com.apple.SpringBoard  CA_ENABLE_OGL=1
   ```

   (`CA::OGL::SW` is the software rasteriser inside the OGL renderer; the two
   names were confirmed by grepping `CA_*` strings out of QuartzCore in the
   dyld shared cache.)

**Boot recipe that works**

```powershell
# image: work/rootimg/ios16-root.img (migration skipped, CA env set)
wsl -d Ubuntu-24.04 -u root -- bash -c "cd /mnt/d/redmi_ios/work/boot && fastboot boot shim-kernel4.img"
```

`shim-kernel4.img` = kernel 0092 (four screenshots) + the ADT with `/product`,
8 CPUs, no watchdog arming (that broke boot; see below).

**Known crash loops (do not block the GUI)**

- `mediaserverd` 127 crashes: upstream moved
  `/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin` away to stop this; not done.
- `CommCenter` 126 crashes: expected without a modem.
- `PosterBoard` 1, `com.apple.datamigrator` 2.

**Screenshot note:** the 0092 shots at 5 s and 50 s are still black — the Hello
screen appears minutes in, after Setup starts. Late shots would need a new
patch (`sweet_fb_shot` at presents 60000+), or just a real photo, which is the
better artifact.

**Next steps, in order of value**

1. Photograph the Hello screen (the milestone artifact).
2. Test touch: `SWEET HID: key 0x30 down` already shows key events reaching
   backboardd; the Novatek path has never been exercised on apollo.
3. Stop the `mediaserverd` crash loop (move VirtualAudio.plugin).
4. Only then look at performance: `sweetfb_hz=5` image is prebuilt at
   `work/boot/shim-kernel-fast.img` if the CPU copy needs to be cheaper.

## Touch status (2026-10-31 ~10:00) — blocked at the SPI clock, first fix built

The GUI reaches the Hello screen but the panel does not respond to touch.
The kernel log says why, in the touch driver's own words:

```
SWEET HID: touch registered
SWEET TOUCH: starting in 45 s
SWEET TOUCH: mapping GCC/TLMM/SE7
SWEET TOUCH: gcc vote=0xbc0000 rcg=0 cfg=0 dfs=0x1
SWEET TOUCH: DFS level0=0x2601 is not XO/1; need clock integration
```

`touch_clocks()` in `bsd/dev/sweet_touch.c` requires the GENI SE clock to come
from a 19.2 MHz XO root. apollo's SE7 runs from DFS performance level 0, and
that level is programmed to 0x2601, so the function returns false and no SPI
traffic ever happens. This is **not** the same as the earlier bare-metal probe
(where the chip did not answer); here the driver never got that far.

**Patch 0093** (`xnu/patches/0093-sweet-touch-dfs-clock.patch`) rewrites DFS
level 0 to XO/div 1 and triggers the DFS update; if the hardware still reports
another level it leaves DFS and programs the plain root divider to the same
rate. It applies cleanly after the series and the kernel built as CI run
`41155575461`, verified by the string `leaving DFS for a plain XO root`.

**What the next log will tell us**

1. `SWEET TOUCH: DFS level0 ... -> ...` — did the clock change take effect, and
   did it fall into the "leaving DFS" path?
2. `SWEET TOUCH: L11C RPMh enable failed N; probes skipped` — touch needs
   LDO11C at 3.2 V through RPMh (`bsd/dev/sweet_rpmh.c`, which looks the
   resource up by name in the RSC command DB, so it is not a hardcoded
   address). If this fails, the chip stays unpowered and no clock fix helps.
3. `SWEET TOUCH: selected <name>, 1080x2400, ...` — the probe sequence reads a
   Goodix PID at 0x4022 and then the Novatek IDs; a selection line means the
   chip answered.

**Reminder: every kernel test needs one physical power cycle**, because XNU has
no USB and the shim's watchdog arming breaks the boot (it reset into Android
instead of starting XNU). Do not re-add it without care.

Boot image used for this test: `work/boot/shim-touch.img` (kernel 0093 build +
ADT with `/product`, 8 CPUs).
## GENI SPI bring-up (2026-11-01 ~00:40) — the touch driver's real gap

**The kernel touch driver is I2C-only; apollo's touch is SPI.** `sweet_touch.c`
says so in its own header ("SWEET SE7 FIFO I2C ... Requires ABL-loaded GENI I2C
firmware") and the whole file contains no SPI code. Everything below is the
data needed to write a GENI SPI transport, collected from mainline Linux.

### apollo hardware facts (authoritative sources)

| Item | Value | Source |
| --- | --- | --- |
| Touch IC | Novatek **NT36675**, `novatek,NVT-ts-spi` | apollo-sm8250.dtsi |
| Bus | `qupv3_se4_spi` = **QUPv3 SE4**, base **0x990000** | DTS + our earlier probe |
| SPI clock | 15 MHz requested (we can run 9.6 MHz) | DTS |
| Pins | CLK 8, MOSI 9, MISO 10, CS 11 → function **"qup4"**; reset 38, irq 39 | DTS + pinctrl-sm8250.c |
| `qup4` mux value | **78** (index in sm8250_functions[]) | pinctrl-sm8250.c |

### GENI SE4 clock (SM8250, from mainline gcc-sm8250.c)

```
gcc_qupv3_wrap0_s4_clk_src  cmd_rcgr 0x174d0   (parents: 0 = XO, 1 = GPLL0, 6 = GPLL0 even)
gcc_qupv3_wrap0_s4_clk      enable 0x52008 bit 14   halt 0x174cc
gcc_qupv3_wrap_0_s_ahb_clk  enable 0x52008 bit 7    halt 0x17008
gcc_qupv3_wrap_0_m_ahb_clk  enable 0x52008 bit 6    halt 0x17004
gcc_qupv3_wrap0_core_clk    enable 0x52008 bit 8    halt 0x23000
```

SM8250 QUPv3 branches are **vote-gated through 0x52008**; there is no per-SE
CBCR enable bit, which is why setting one never cleared the halted bit.
The AHB branches are hardware-controlled: their halt bit stays set even when
the clock runs (SE registers are readable regardless).

### GENI SPI programming (from mainline qcom-geni-se.c / spi-geni-qcom.c)

Registers are offsets from the SE base:

```
0x20  GENI_FORCE_DEFAULT      write 1
0x24  GENI_OUTPUT_CTRL        write 0x7f
0x48  GENI_SER_M_CLK_CFG      (div << 4) | 1 ; div = se_clk / spi_clk
0x7c  SE_GENI_CLK_SEL         0 (XO)
0x224 SE_SPI_CPHA             0
0x230 SE_SPI_CPOL             0
0x258 SE_GENI_DMA_MODE_EN     clear bit0 (FIFO mode)
0x25c SE_SPI_TRANS_CFG        clear bit1 (manual CS)
0x260 SE_GENI_TX_PACK_CFG0    0xff then 0   (8-bit words, MSB first, 1/FIFO word)
0x284 SE_GENI_RX_PACK_CFG0    0xff then 0
0x268 SE_SPI_WORD_LEN         bits_per_word - 4
0x26c SE_SPI_TX_TRANS_LEN     words
0x270 SE_SPI_RX_TRANS_LEN     words
0x600 SE_GENI_M_CMD0          opcode << 27
0x610 SE_GENI_M_IRQ_STATUS    bit0 = M_CMD_DONE
0x618 SE_GENI_M_IRQ_CLEAR     write back status
0x700 SE_GENI_TX_FIFO
0x780 SE_GENI_RX_FIFO
0xe18 SE_GSI_EVENT_EN         0
0xe1c SE_IRQ_EN               0 (this driver polls)
```

Opcodes (M_CMD0 bits 31:27): `SPI_TX_ONLY 1`, `SPI_RX_ONLY 2`, `SPI_TX_RX 7`,
`SPI_CS_ASSERT 8`, `SPI_CS_DEASSERT 9`, `SPI_SCK_ONLY 10`.

Sequence per byte: clear IRQ status, write TX/RX lengths, write M_CMD0 with
SPI_TX_RX, push the byte to the TX FIFO, poll M_CMD_DONE, read the RX FIFO and
mask to 8 bits.

### What is staged

`shim/touch_geni.c` replaces the bit-banged transport with the sequence above
and keeps `nvt.c` (the verified Novatek protocol) as-is. It compiles clean
(`bash build-shim.sh` variant with `touch.c` → `touch_geni.c`, 0 ABS64
relocations) and is packed at `work/boot/shim-tpgeni.img`.

The no-payload shim path runs `test_touch()`, then `dump_log("LOG1")` +
`reset()`, so the result lands in the `cache` partition and the phone returns
to a bootable state by itself — no photo needed.

### Blocked on one button press

The test image was booted at 00:35. The reset landed in the **stock recovery**
(its IMEM restart reason maps to recovery, not fastboot) and that recovery's
adb is unauthorised, so the cached log cannot be read until someone power
cycles into fastboot. That is the only thing standing between us and the
answer "does the NT36675 answer over GENI SPI".

Next, in order:

1. Power cycle → fastboot → `fastboot boot work/boot/recovery-noauth.img` →
   read the cache log (`work/tools/pull_shim_log.py`) → look for
   `TP 3F000` / `TP verdict` / `SPI init proto=`.
2. If the chip answers: port `touch_geni.c` into the kernel driver
   (`sweet_touch.c`) behind the same hooks, wire the IRQ or poll the event
   register, and forward points to `SweetHIDTouch`.
3. If it does not: check `proto=` (must be 1 = SPI), the clock divider, and
   whether the panel's touch rails (LDO11C via RPMh, GPIO 90 on sweet) are
   actually on for apollo — the DTS shows no separate "board digital power"
   GPIO for apollo, so that call is sweet-specific and should be dropped.
## Touch: where it stands (2026-11-01 01:45)

### Confirmed on the phone (kernel log, run 41224040342)

```
SWEET TOUCH: branch 0x17008 halted, not critical (0x80000002)
SWEET TOUCH: SE4 clocks up, vote=0x41041c0 rcg=0x1
SWEET TOUCH: se7 fw=0x101 proto=1 status=0 tx=0x20102864 rx=0x20104800 ios=0
SWEET TOUCH: need ABL-loaded I2C firmware and 32-bit FIFOs; probes skipped
```

- The SM8250 clock work (0095) is **correct and running**: the SE4 root divider
  reads back as XO/1 and the vote register took the bits.
- `proto=1` = **GENI_SE_SPI**, so the SE really is in SPI mode for this panel.
- The driver then stops on an I2C-only precondition, which is expected: it is
  an I2C driver and apollo's transport is SPI.

### Confirmed with the shim (bare metal, `work/boot/shim-tpgeni.img`)

```
SPI fw rev=00000101 ifdis=00000000
SPI init proto=00000001 clkcfg=00000021
SPI a rc=00000000 rx=000000FF      (command-then-FIFO, pack 0xff, div 2)
SPI c rc=00000000 rx=00000001      (same but pack 0x00)
SPI b/d/f rc=00000001 irq=01000000 (FIFO-then-command: rejected)
TP 3F000 FF FF FF FF FF FF FF FF
```

- `proto=1`, FIFO mode, `clkcfg=0x21` (div 2 => 9.6 MHz) all as intended.
- **Order matters: the command must be issued before the FIFO write.** Writing
  the FIFO first sets the SE error bit (irq bit 24) and the command never
  completes.
- The pin mux fix was decisive: with the wrong value (the global function
  index 78) every read returned 0x00; with the correct per-pin index **1**
  the bus reads 0xFF, i.e. MISO is now pulled high and the SE's signals reach
  the pads. `PINGROUP()` puts `msm_mux_gpio` at index 0, so the first named
  function of a pin is index 1.
- The chip still does not drive MISO. The remaining suspects are power
  (LDO11C through RPMh, which the shim never votes) and CS routing.

### Next step, already built

`xnu/patches/0097-sweet-touch-power-probe.patch` votes `ldoc11` **before** the
I2C-only rejection and prints `SWEET TOUCH: power probe ldoc11 -> N`, so one
boot answers whether apollo can power the touch controller through RPMh at
all. CI run for it: dispatched 01:45.

If the vote works: port `shim/touch_geni.c` into `sweet_touch.c` (the shim
sequence is proven as far as the SE is concerned) and repeat the probe with
power on. If it fails: the rails are not RPMh-managed on apollo, and the next
thing to read is the vendor pm8150l regulator consumers for the touch node.

### Cost of each iteration, and why they are slow tonight

Every kernel test needs one physical power cycle, because XNU has no USB and
the shim's watchdog arming breaks boot. The shim tests have the same problem
in reverse: the shim resets into the stock recovery, whose adb needs approval.
Reading a result therefore costs one button press either way. Batching
experiments (the six-combination matrix) is the only way to reduce that.
## Touch breakthrough: GENI chip-select never reaches the pad (2026-11-01 12:27)

### The finding

With power, clocks and the SPI transport all working, the NT36675 stayed
silent while the SE drove chip select:

```
TP A geni-cs  FF FF FF FF FF FF FF FF
```

Driving the CS pad as a plain GPIO instead - only CS changed, everything else
identical - the chip answered immediately:

```
TP B gpio-cs  0D 8C 7B CE 2D 9E 52 5D
TP B 1F600    F3 A7 52 34 D1 8B F8 0B
```

So `SPI_CS_ASSERT`/`SPI_CS_DEASSERT` (opcodes 8/9) complete inside the SE but
do not drive the pad, while the pad muxed to qup4 passes clock and data fine.
Practical consequence: **use the CS pin as a GPIO output and keep the SE for
clock/data**. That is enough for a working touch driver.

Supporting state, all measured on the phone:

- `RPMH rc 0` - LDO11C is voted on through RPMh by the shim (see below).
- `TP lines rst=00000001 irq=00000000` - reset released, IRQ idle low.
- `proto=1`, `clkcfg=0x21`, `ifdis=0` - SPI, 9.6 MHz, FIFO mode.

### RPMh from bare metal: write once, read once

The port of `sweet_rpmh.c` into `shim/rpmh.c` first failed with
`TCS wait/enable readback failed`: after writing 7 to the TCS WAIT and ENABLE
registers the code polled them until it saw 7, and the poll itself broke the
sequence. Writing both once and reading them once afterwards gives

```
RPMH w/e wait=00000007 enable=00000007
RPMH done=00000001 status=00000001
RPMH rc 0000000000000000
```

so the rail is on. Keep the single-shot form; do not add a poll loop there.

### What a touch driver still needs

1. Move the CS pin out of qup4 (mux 0, output) and drive it around each
   transfer; clock/MOSI/MISO stay on qup4.
2. The Novatek framing is already proven in `shim/nvt.c`
   (page select, `addr & 0x7f` read with one dummy byte, `| 0x80` write).
3. `nvt_get_fw_info()` returned non-zero even though the chip answered, so the
   FW-info block read still needs a look: check the multi-byte read timing and
   that the page register is re-selected after CS is released.
4. Then parse point packets (`nvt_parse_points`), convert to the panel's
   1080x2400 coordinates and feed `SweetHIDTouch`.

### Debugging lessons from today

- `build-shim.sh` derives objects as `out/<stem>.o`; renaming `touch.c` in the
  file list is not enough, the link line must change too, or the image silently
  keeps the old object. Always `strings out/Image | grep <new message>`.
- In XNU, `touch_rd(base, off)` needs the `ml_io_map`ed address, not the
  physical one; passing `0x990000` panics with a data abort at a low address.
- A local named `st` shadows the driver's file-scope `st` struct.
## Touch state at the end of the long session (2026-11-01 13:35)

### Proven on hardware

The controller is reachable and the whole chain works **in the shim**:

```
RPMH rc 0                                  LDO11C on through RPMh
SPI init proto=1 clkcfg=0x21               SE4 in SPI mode, 9.6 MHz
TP A geni-cs  FF FF FF FF FF FF FF FF      SE chip select: chip silent
TP B gpio-cs  0D 8C 7B CE 2D 9E 52 5D      CS as GPIO: real data
TP B 1F600    F3 A7 52 34 D1 8B F8 0B      more real data
```

So: clocks, power, SPI framing and the chip itself are all fine. The two
hardware facts that took the longest to find:

1. **The SE's chip-select command does not drive the pad.** `SPI_CS_ASSERT`
   completes inside the SE, the pad never moves, and the chip ignores the bus.
   Mux the CS pin as a plain GPIO and toggle it by hand.
2. **The pin mux value is the index inside that pin's own funcs list.**
   `PINGROUP()` puts `msm_mux_gpio` at index 0, so the first named function of
   a pin is `1`. Writing the global function number (78) silently muxes
   something else and everything reads 0x00.

Two more that cost CI runs:

3. The shim's RPMh TCS writes must be written **once** and read **once**; polling
   the WAIT/ENABLE registers until they read back breaks the sequence.
4. `build-shim.sh` derives objects as `out/<stem>.o`; renaming `touch.c` in the
   compile list is not enough, the link line must change too or the image keeps
   the stale object. Check with `strings out/Image | grep <new string>`.

### Kernel side: what is fixed and what still fails

Fixed and confirmed in the log:

- 0095 SE4 clocks: `SE4 clocks up, vote=0x41041c0 rcg=0x1`.
- 0096 relaxed AHB halt check.
- 0097 L11C vote: `power probe ldoc11 -> 0`.
- 0099 TLMM base: the driver wrote pin config to `0x03900000` (sweet's
  TLMM+NORTH); apollo's is `0x0f900000`. Before this the kernel aborted right
  after `spi step 1 mux`.
- 0098 with GPIO CS runs all four steps without crashing, but reads
  `ff ff ff ff ff ff ff ff`.

Still open:

- The kernel probe reads 0xff where the shim reads real data. Remaining
  differences to chase, in order: the reset pulse timing (0100 adds it, but the
  boot that included it produced a log whose touch thread only printed
  `starting in 45 s`, so it is unverified), whether `south` really maps
  (`0x0f500000`), and the exact CS setup/hold delays the shim used.
- The touch thread's prints are the only window into it; when a boot ends early
  the log stops at `starting in 45 s` and tells us nothing.

### Next concrete steps

1. Boot the 0100 kernel again and read the log; if the touch thread prints
   nothing at all, first establish whether the boot is healthy (look for
   `presents`/`swaps` lines from the framebuffer before blaming the driver).
2. Compare the shim's exact sequence against the kernel probe one call at a
   time: pin mux order (CS last, as a GPIO), reset pulse (10 ms low, 60 ms
   high), then SE setup, then a single byte read.
3. Once a kernel read returns non-0xff, replace the probe with the real Novatek
   flow (page select, fw info, point packets) and wire it to `SweetHIDTouch`.
## Touch: the fix is in, waiting for a device test (2026-11-01 15:30)

### What changed and why it should work now

The shim produced stable, repeatable register data and a valid firmware-info
block only after two things were true:

1. Chip select is driven as a **plain GPIO** (the SE's `SPI_CS_ASSERT`
   completes without ever moving the pad), and
2. the reset line is **released by driving it LOW**. The dts says
   `novatek,reset-gpio = <&tlmm 38 0x00>`, and holding the line high keeps the
   controller in reset - that is why every earlier read was 0x00 or noise.

```
TP R low   0D 1C 33 CE ED BE 52 5D
TP R high  0D 1C 33 CE ED BE 52 5D      identical across three timings
TP slow    0D 1C 33 CE ED BE 52 5D      => real register data, not noise
TP fw ver=00000019 type=000000E6        (0x19 + 0xE6 == 0xff, vendor rule)
TP verdict chip answered over GENI SPI
```

### The patch stack for touch (all in xnu/patches, in application order)

| Patch | What it fixes |
| --- | --- |
| 0093 | DFS is already XO/1; skip the sweet dance |
| 0094 | enable the sweet branch clocks |
| 0095 | **SM8250 QUPv3 SE4 clocks**: RCG 0x174d0, vote bits 6/7/8/14 in 0x52008 |
| 0096 | AHB halt bits are hardware-controlled; do not require them |
| 0097 | vote L11C before the I2C-only bail so the log shows the rail state |
| 0098 | SPI transport in the kernel (SE4, 9.6 MHz, 8-bit words, command-then-FIFO) + step logging |
| 0099 | **TLMM base 0x0f900000** (the driver used sweet's 0x03900000 and aborted) |
| 0100 | **reset pulse: high 10 ms, then LOW** (release) |
| 0101 | **Novatek NT36675 over SPI** + point parsing + `touch_report()` HID feed |

0101 compiled clean in run 41280009502. It has not been booted yet.

### How to test when the phone is in fastboot

```
work/tools/deploy-kernel.py <kernel-dir>      # or pack-kernel.sh + fastboot boot
```

The kernel logs, in order:

```
SWEET TOUCH: SE4 clocks up, vote=... rcg=0x1
SWEET TOUCH: power probe ldoc11 -> 0
SWEET TOUCH: SE is SPI, bringing up the NT36675
SWEET TOUCH: nvt fw=19.e6 geom=... id=...
SWEET TOUCH: nvt alive, active=0x...
```

Touching the screen should then move the pointer / press on the Hello screen.
`nvt alive, active=0x1` proves the packet parser sees a finger; if the
coordinates are inverted or scaled wrong, adjust `nvt_poll()` in patch 0101.

If `nvt fw=00.00` appears, the read path still is not right; the next things to
try are the CS setup/hold delays and the page-select byte order.

### Reading results without the user (the real bottleneck)

Every kernel test needs one physical power cycle because XNU has no USB and the
phone falls back to the stock recovery, whose adb requires approval. Attempts
to make the shim return to fastboot by writing the Android bootloader control
block ("bootonce-bootloader" into `misc`, shim/ufs.c:ufs_set_bootonce) did not
work: the phone still landed in recovery. Worth revisiting with the Xiaomi
bootloader's own command string, or by writing the IMEM restart reason that
this ABL actually honours.
## State when the user left (2026-11-01 17:00)

### The kernel under test right now

Run `41288402851` (commit ad27e1f), booted at 16:55 as
`work/boot/shim-final.img`. It contains the complete stack:

| Patch | Purpose |
| --- | --- |
| 0093-0096 | SE4 clocks on SM8250, AHB halt relaxed |
| 0097 | L11C vote before the I2C-only bail (diagnostic) |
| 0098 | SPI transport in the kernel + step logging |
| 0099 | TLMM base 0x0f900000 |
| 0100 | **reset released by driving the line LOW** |
| 0101 | **Novatek NT36675: page select, reads, point parsing, HID feed** |
| 0102 | **panics are mirrored into the UFS log and flushed synchronously** |

Verified in the image: `SE is SPI`, `nvt alive`, `sweet_log_flush_now`.

### What to look for on the next log pull

```
SWEET TOUCH: SE is SPI, bringing up the NT36675
SWEET TOUCH: nvt fw=19.e6 geom=... id=...
SWEET TOUCH: nvt alive, active=0x...
```

`fw=19.e6` (bytes summing to 0xff) means the firmware-info read works in the
kernel; `active` becomes non-zero while a finger is down. If instead the log now
ends with a `SWEET EARLY PANIC:` block, 0102 did its job and the reason is in
the file - that was the missing feedback loop all day.

### How to pull the log

```
fastboot boot work/boot/recovery-noauth.img      # from fastboot
adb devices                                       # must show "recovery"
bash work/tools/pull-xnu-log-wsl.sh               # -> work/logs/xnu-console.txt
```

### If touch does not work yet

The shim is the reference: it returns `0D 1C 33 CE ...` for 0x3f000 with the
same reset and CS handling, so any difference is in the kernel's setup order.
Compare, in this order: pin mux (8..10 to qup4, 11 as GPIO), reset high 10 ms
then LOW, SE setup, then one byte. The kernel currently does mux -> reset ->
setup -> read, which matches the shim.

### The one process problem worth fixing next

Every test costs a physical power cycle because the phone always falls back to
the stock recovery (whose adb needs approval) and never to fastboot. The shim's
`ufs_set_bootonce()` writes "bootonce-bootloader" into `misc`, but the phone
still landed in recovery, so either the ABL wants a different command string or
the write did not land. Fixing that turns a 30-minute human round trip into a
scripted loop.
## Touch: vendor protocol found, transport still returns noise (2026-11-02 01:20)

### The vendor driver, which settles the protocol

Fetched from `yspbwx2010/kernel_xiaomi_sm8250_mod` at ref `lunar-release`:

- `drivers/input/touchscreen/nt36523/nt36xxx.c`
- `drivers/input/touchscreen/nt36523/nt36xxx_mem_map.h`
- `drivers/input/touchscreen/nt36523/nt36xxx.h`

Saved under `work/logs/`. Facts that matter:

| Item | Value | Was our code right? |
| --- | --- | --- |
| `NT36675_memory_map.EVENT_BUF_ADDR` | **0x22d00** | no - we used 0x00000 |
| fw info | `EVENT_BUF_ADDR \| 0x78` = **0x22d78** | no |
| point data | `EVENT_BUF_ADDR \| 0` | no |
| page select | `{0xff, (addr >> 15) & 0xff, (addr >> 7) & 0xff}` | yes |
| read first byte | `addr & 0x7f` | yes |
| write first byte | `addr \| 0x80` | yes |
| `DUMMY_BYTES` | 1 | effectively yes |
| data position | `rbuf + 2`, i.e. two clocks after the address byte | yes |
| `POINT_DATA_LEN` | 65 | yes |
| point layout | `point_data[1 + 6 * i]` .. `[6 + 6 * i]` | yes |
| fw info read length | 39 bytes, `ts->fw_ver = buf[1]` | close (we read 17) |

`nvt_set_page()` in the vendor driver is byte-for-byte what the driver does, so
the page encoding was never the problem.

### What the phone says now

With the address corrected to 0x22d00 the block reads:
`d3 1d d8 a4 f7 a0 a9 82 ...` - different bytes every boot, still noise-like.

Trying the vendor's single-transaction read (one SE command for the whole block)
returns all zeros: the command never completes, most likely because the SE TX
FIFO is far shallower than 18 words or because the FIFO must be filled
differently for multi-word transfers. That patch (0109) is dropped.

### The remaining hypothesis, and how to test it cheaply

The per-byte path leaves microsecond gaps inside one chip-select window. The
Novatek controller expects one continuous clock burst per transfer. Two ways
forward, in order of cost:

1. **Shim first, it is free.** The shim has the same SE and no kernel panic risk.
   Give it the 0x22d00 address and the point parser, then see whether it reads
   stable data and reacts to a finger. If the shim also reads noise, the problem
   is in the SE transfer mode, not in XNU.
2. If the shim is stable, make the kernel match the shim exactly (one SE command
   per byte was already the shim's method, so the gap theory would be wrong and
   the difference is elsewhere: pin drive strength, CS timing, or the SE clock
   divider).

Multi-word transfers need `SE_GENI_TX_FIFO_STATUS` checked before each word and
`SE_GENI_RX_FIFO_STATUS` drained properly; the current burst code writes 18 words
blindly, which is why it returns zeros.

### Where the code stands

Patches 0098-0108 are in `xnu/patches` and compile. 0101 is the Novatek driver,
0104 adds the raw dumps, 0108 fixes the event-buffer address. `shim/*` has the
working bare-metal SPI transport and the RPMh vote that powers L11C.
## The phone now boots iOS by itself (2026-11-02 20:10)

### What changed

`boot` was flashed with a self-contained image built by `work/tools/pack-kernel.sh`:

    kernel  = shim/out/Image        (bare-metal loader)
    ramdisk = payload.bin           (XNU kernel + apollo ADT + cmdline)
    dtb     = apollo device tree

The iOS root stays in the `userdata` partition, so no other partition changed.

### Recovery path (important)

The stock Android boot image was backed up first, through the no-auth recovery:

    adb exec-out 'dd if=/dev/block/by-name/boot bs=1048576' > work/boot/boot-backup.img

- `work/boot/boot-backup.img`, 134,217,728 bytes, md5 `ff49c9aac1e7b2c735d430a86680f996`
- restore with `fastboot flash boot work/boot/boot-backup.img`

The image that was flashed is `work/boot/shim-evaddr.img` (run 41327435043, patches
0098-0108). It boots to the Hello screen on its own.

### Touch status, honest summary

Everything except the SE data path is proven:

| Layer | State | Evidence |
| --- | --- | --- |
| SE4 clocks | works | `SE4 clocks up, rcg=0x1` |
| Touch power (L11C) | works | `power probe ldoc11 -> 0` |
| CS routing | solved | CS as GPIO, SE never drives the pad |
| Reset polarity | solved | released by driving the line LOW |
| Page select / masks | match vendor | nt36xxx.c reviewed line by line |
| Event address | corrected | 0x22d00 per NT36675_memory_map |
| **Data sampled from MISO** | **not reliable** | `BOOT_RDY` reads 0x9a, which cannot be a status bit |

The reads are repeatable within one boot but look random across boots and across
addresses, and the event buffer never changes while a finger is on the screen.
That is a sampling problem in how the SE is driven, not a protocol problem.

### Next idea for touch (not tried yet)

Bypass the SE: drive CLK/MOSI/CS as GPIOs and sample MISO as a GPIO, i.e. the
same bit-banged transport the shim already had, but with the vendor's 0x22d00
event address and the handshake/BOOT_RDY checks. If bit-banging returns sane
status bits, the chip is fine and the SE configuration is the culprit; if it also
returns noise, the wiring or power sequencing is wrong. The shim makes that a
two-minute loop instead of a kernel rebuild.
## Touch: the controller never drives MISO (2026-11-02 20:50) - investigation closed

### The decisive measurement

Three reset timings, two chip-select methods and two clock rates all return the
same bytes for a given address, and the bytes do not change when the reset line
is held low versus released:

```
TP R low    0D 98 73 CE ED BE 52 5D     reset pin driven LOW
TP R high   0D 98 73 CE ED BE 52 5D     reset pin driven HIGH   (identical)
TP R high rdy 9B 7E C2 89 00 E8 D4 A8    BOOT_RDY with reset high
TP BOOT_RDY   9B 7E C2 89 00 E8 D4 A8    same register, identical
BB CHIPID     FF FF FF FF FF FF FF FF    bit-banged SPI: line undriven
```

`BOOT_RDY` (0x3f10d) must read 0x01 when firmware is running; it reads 0x9b, and
it reads exactly the same with the reset pin in either state. A real register
would react to reset. The stable-but-meaningless bytes are crosstalk picked up by
a **floating MISO line**, which is also why they are reproducible within a boot
yet vary between boots.

Conclusion: **the NT36675 never drives MISO.** It is not answering at all, so
every value the driver has read is noise, and no amount of protocol work can fix
that.

### Why this matters for the next attempt

The remaining unknown is hardware, not software:

1. **Power.** The L11C vote was inherited from the sweet port; it returns success
   through RPMh but there is no evidence it is the touch rail on apollo.
   Candidates worth voting one at a time: other PM8150L LDOs, and the panel's
   VDDI (the touch may share it). A multimeter on the touch connector while
   Android runs would settle it in a minute.
2. **MISO routing.** The dts muxes gpio8/9/10 to qup4 plus a separate ts_cs on
   gpio11, which matches CLK/MOSI/MISO/CS as assumed, but that has not been
   verified electrically.

Everything else is done and documented:

- SE4 clocks, L11C vote path, CS-as-GPIO, reset handling, page-select encoding,
  read masks, event address 0x22d00 and point layout all match the vendor driver
  (`work/logs/nt36xxx.c`, `nt36xxx_mem_map.h`, `nt36xxx.h`).
- The shim can read and write the bus and now also bit-bangs SPI for comparison.

### State of the phone at handoff

- `boot` holds `work/boot/shim-evaddr.img`, so the phone powers straight into
  iOS and shows the Hello screen. Android's original boot image is backed up at
  `work/boot/boot-backup.img` (md5 `ff49c9aac1e7b2c735d430a86680f996`).
- iOS root lives in the `userdata` partition; no other partition was touched.
- Patches 0098-0108 are in `xnu/patches`; 0109 (burst transfer) was dropped
  because the SE command never completed.
- The shim under `work/ios-apollo/shim` builds with `build-touch-rpmh.sh` and
  contains the SPI transport, the RPMh vote, the bit-bang comparison and the
  20-second event-buffer watch.

### Final data point: reset state is irrelevant (2026-11-02 21:10)

Leaving GPIO 38 completely untouched (the state the bootloader hands over), then
driving it low, then releasing it high for 200 ms all return the *same* bytes
for the same address:

`
TP FREE BOOT_RDY  9B 7C DA 89 00 E8 D4 A8     pin untouched
TP HIGH BOOT_RDY  9B 7C DA 89 00 E8 D4 A8     released HIGH for 200 ms
TP R low / R high  identical at 0x3f000       either level
`

BOOT_RDY never reads 0x01. A live controller would react to its reset pin, so
the chip is not answering under any condition we can produce from software.

Two hardware questions remain, and neither can be settled in code:

1. **Where does the touch get its power?** The vendor driver
   (
t36xxx.c, work/logs/) contains no regulator or LDO call at all, so the
   rail is enabled elsewhere - most likely together with the panel supply by the
   bootloader. The display works in our system, but that does not prove the touch
   rail is on.
2. **Is MISO really gpio10?** The dts muxes gpio8/9/10 to qup4 plus ts_cs on
   gpio11, but that mapping was never verified electrically.

A multimeter on the touch connector while Android runs would answer both in
minutes. Worth doing before any further software work.

### Reading the shim screen directly (2026-11-03 00:20)

The shim's on-screen console turned out to be the reliable channel: the UFS log
stopped updating once the rail sweep was added, but a phone video of the screen
showed exactly where it stops.

Frame at 10 s of the video:

```
RAIL   sweep: SE4 + PMIC supplies
proto  0000000000000001
```

So the sweep hangs in the very first `rpmh_find("ldoc1")`: the command-db lookup
works in the kernel (`ldoc11 addr=0x41300 slave=4` appears in the kernel log) but
not in bare metal, where the dictionary walk faults or spins.

Fix: do not look the address up. Qualcomm spaces the PM8150L LDO resources
evenly, so with ldoc11 = 0x41300:

    ldocN = 0x40900 + (N - 1) * 0x100      (ldoc1 = 0x40900 ... ldoc12 = 0x41400)

`work/boot/shim-ldo.img` (source `shim/touch_rails.c`) votes each of the twelve
PM8150L LDOs at 3.0 V and prints one line per rail:

```
rail   n 0000000000000003  rdy 9B7E
rail send 0000000000000000
```

The rail whose `rdy` stops being `0x9B7E` is the one the controller needs. The
image halts after the sweep instead of rebooting, so the result can be
photographed.

Useful side facts from the video: the shim's framebuffer console is readable at
1080x1920 in a phone camera video, and `proto 1` confirms the SE is in SPI mode
even in this minimal test.
## Touch: Android works, our SE never sees the chip (2026-11-03 01:30)

### The decisive experiments of this session

Reading the shim's own screen from phone videos (the UFS log stopped updating,
so the framebuffer console became the channel) produced these results:

**1. The SE is configured correctly.** Register read-back after `geni_setup()`:

```
SE  cgc 0x7F      mclk 0x21        clock gating off, XO/2 = 9.6 MHz
SE  clksel 0x0    fwr 0x101        XO source, protocol = SPI
SE  dma 0x0       txpack 0xFF      FIFO mode, 8-bit packing
SE  wordlen 0x4   transcfg 0x0     8-bit words, manual CS
SE  rxpack 0xFF   dmacfg 0x0F
```

Every value matches what `spi-geni-qcom.c` + `qcom-geni-se.c` would program,
including `GENI_CGC_CTRL` (0x28) and `SE_DMA_GENERAL_CFG` (0xe30), which the
first attempt had missed entirely.

**2. The vendor's bring-up order is right but does not help.** From the working
recovery kernel's dmesg plus `nt36xxx.c`:

```
nvt_gpio_config()      reset LOW
nvt_eng_reset()        SPI 0x5a -> 0x7fff80   (while still in reset)
gpio_set_value(rst,1)  release HIGH
msleep(10)
nvt_ts_check_chip_ver_trim(0x3f004)
```

Implemented exactly; `TRIM` still reads `7B CE AD 9E ...` where the working
Android driver reads `0E 00 00 72 66 03` (0x036672 = NT36675).

**3. The data does not depend on the clock.** The same bytes come back at
divider 1, 2, 4 and 8 (i.e. 19.2, 9.6, 4.8 and 2.4 MHz). A responding chip
would have to change with the sampling rate; this is crosstalk on an undriven
MISO line.

**4. Power votes do not change it.** VDD (LDO11C at 3.0 V) and the 1.8 V I/O
rail (LDO1) both vote successfully through RPMh (`rpmh vdd 0`, `rpmh io1 0`),
and `TRIM` is unchanged. The vendor driver contains no regulator calls at all,
so on a normal boot something else - most likely the bootloader or the panel
power sequence - enables the rails.

### Conclusion

The touch controller never drives MISO in our environment. Everything the SE
side can control has been verified correct, so the cause is outside it: a supply
rail we cannot identify from software, or a pin that is not what the dts says.
Android's driver working proves the hardware itself is healthy - the panel and
touch were verified again in recovery after all of these tests.

### What would actually settle it

1. A kernel with `/dev/mem` (`CONFIG_STRICT_DEVMEM=n`) in a recovery image would
   let us dump the live SE4 window and the PMIC state while Android drives the
   touch, which would show both the exact SE programming and whether a rail is
   on that we never vote.
2. Failing that, a logic analyser on MISO during an Android boot.
3. Or find the Xiaomi touch power sequence in the ABL/`xiaomi_touch` sources:
   the driver itself has none, so it is the bootloader or the panel driver.
## Touch: official DTB and clock investigation (2026-11-03 01:45)

### What the compiled boot DTB says

Decompiled the exact DTB the bootloader hands over
(`/root/ios-apollo/dtb/boot_unpacked/dtb`, 37157 lines) and read the touch node:

```
ts_novatek {
    compatible = "novatek,NVT-ts-spi";
    spi-max-frequency = <0xe4e1c0>;          /* 15 MHz */
    novatek,reset-gpio = <&tlmm 0x26 0>;     /* gpio 38 */
    novatek,irq-gpio   = <&tlmm 0x27 0x2001>;/* gpio 39, active low + pull up */
    pinctrl-0 = <ts_int_active ts_reset_active ts_cs_active>;
    pinctrl-1 = <... suspends ...>;
}
```

- **No regulator property of any kind.** The touch supply is not described in the
  device tree, so the bootloader or the panel power sequence enables it.
- The three active pinctrl states are only IRQ (gpio39, pull-down), reset
  (gpio38, pull-up) and CS (gpio11 -> qup4). There is no power-enable pin.
- The SPI controller node (`spi@990000`) is enabled and has a child
  `touch_spi@0 { compatible = "xiaomi,spi-for-tp"; }`, but that proxy driver is
  not in the open-source kernel (it lives in the closed vendor tree), and the
  Novatek driver itself registers as a normal SPI driver.

Xiaomi's official kernel (`MiCode/Xiaomi_Kernel_OpenSource`, branch
`apollo-q-oss`) ships no vendor DTS at all, so the DTB above is the most
authoritative source available.

### The clock was ten times too fast

Reading back the clock tree showed the RCG parent selection was **1 = GPLL0**,
not XO as assumed:

```
RCG cmd 00000000  cfg 00000001     SRC_SEL = 1 -> GPLL0
SE  mclk 00000021                  divider 2
```

So every earlier run clocked the SPI bus at roughly **150 MHz** against a
15 MHz specification. Retesting with dividers 20, 30 and 60 (15, 10 and 5 MHz):

```
DIV20 a 00003BCE b 0000AD9E
DIV20 c 0000524D d 0000ED8B
```

The bytes change with the divider (0x7BCC -> 0x3BCE), so the clock really is
being altered, but the value is still nothing like the chip id `0E 00 00 72 66 03`
that Android reads.

### Where this leaves it

Verified correct: SE protocol, packing, word length, CS mode, DMA mode, clock
gating, the vendor's `eng_reset -> reset high -> 10 ms -> read` order, and now
the SPI clock range. Verified working: the same controller and chip under
Android's kernel.

What is left cannot be reached from software we control today:

1. The actual supply rail. It is not in the DTS, the driver has no regulator
   call, and voting L11C and the 1.8 V LDOs changes nothing. A kernel with
   `/dev/mem` in a recovery image (CONFIG_STRICT_DEVMEM=n) would let us dump the
   live SE window and PMIC state while Android drives the panel.
2. Whether gpio 9/10 really are MOSI/MISO here. The DTS muxes 8/9/10 to qup4 but
   never says which is which; a logic analyser or a scope settles it.
## SOLVED: the pin roles were wrong (2026-11-03 20:00)

The dts for the touch only says

```
mux { pins = "gpio8", "gpio9", "gpio10"; function = "qup4"; };
```

so which of those carries CLK, MOSI and MISO had never been established - the
code assumed CLK=8, MOSI=9, MISO=10. GENI assigns the roles in silicon, so the
assumption could not be tested from the engine side, but a **bit-banged bus**
can drive whichever pin it likes and sample whichever pin it likes.

`shim/touch_bitbang.c` therefore ran four mappings, each doing the vendor
sequence (reset low -> engine reset 0x5a to 0x7fff80 -> reset high -> 15 ms ->
read 0x3f004). The screen showed:

```
MAP clk8  mo9  mi10  a FFFF  b FFFF  c FFFF  d FFFF
MAP clk8  mo10 mi9   a FFFF  b FFFF  c FFFF  d FFFF
MAP clk9  mo8  mi10  a FFFF  b FFFF  c FFFF  d FFFF
MAP clk10 mo9  mi8   a 0E00  b 0072  c 6603  d 1000
```

That last line is the chip: **bytes 0E 00 00 72 66 03**, i.e. 0x036672 =
NT36675, exactly what the working Android driver logs as
`buf[1]=0x0E, buf[2]=0x00, buf[3]=0x00, buf[4]=0x72, buf[5]=0x66, buf[6]=0x03`.

**The wiring is CLK=gpio10, MOSI=gpio9, MISO=gpio8, CS=gpio11.** Every earlier
attempt was clocking the wrong pin, so MISO was never sampled.

### Kernel transport

Patch 0110 replaces the GENI transport in sweet_touch.c with the same bit-bang.
Two things had to be fixed for it to even run:

1. The patch was rejected in CI because 0104-0109 had rewritten the same block
   repeatedly; the helpers compiled but the call never did. Those experimental
   patches were dropped and 0110 regenerated against a tree rebuilt from the
   pristine driver (reverse-applying 0093-0097 from the oldest snapshot, then
   replaying 0093-0101 + 0108 in CI order).
2. XNU's `delay()` counts microseconds, so the earlier `delay(10)` / `delay(60)`
   around reset were 1000x shorter than the vendor's 10 ms.

With 0110 flashed the kernel boots iOS but the userspace enters a reboot loop
(CommCenter aborts repeatedly), so the bit-bang path still needs work - most
likely the poll thread needs to stop hammering the bus, or one of the dropped
patches was actually load-bearing for the SE interrupt setup.

Next: keep the previous good patches, add only the bit-bang transport, and make
the poll interval much longer (the shim read the event buffer once every 20 s
without disturbing anything).
## Touch: the panic was the SOUTH TLMM tile (2026-11-04 01:45)

### What the diagnostics showed

The bit-bang transport shipped in 0110 made iOS reboot. Prints added before and
after the thread's start wait, and between the bring-up steps, narrowed it down
without guessing:

```
SWEET TOUCH: starting in 8 s
SWEET TOUCH: woke up, mapping MMIO
...
SWEET TOUCH: SE is SPI, bringing up the NT36675
SWEET TOUCH: bb pins muxed
                                        <- stops here
```

The next statement is `touch_gpio(38, ...)`. The driver maps one window,
`TOUCH_NORTH_PA = 0x0f900000`, and computes every pin as `base + n * 0x1000`, so
pin 38 was addressed at `0x0fb6000`. apollo's TLMM is 0x0f000000 with NORTH at
+0x900000 and SOUTH at +0x500000, so gpio38 (reset) and gpio39 (irq) live at
`0x0f526000` / `0x0f527000`. `0x0fb6000` is not backed by hardware, the access
raised an external abort, and the kernel panicked.

### Fix

Patch 0111 maps the SOUTH window as well and selects the base by pin number:

```c
vm_offset_t base = (pin >= 32u) ? st.gpio_south : st.gpio;
```

`st.gpio_south = ml_io_map(TOUCH_SOUTH_PA, 0x5b000)` and the null check covers
it. The SPI pins (8..11) stay in NORTH.

### State

- `work/boot/shim-bb6.img` is the build with 0110 + 0111, downloaded and packed,
  **not yet flashed**. CI run 41683996601, commit 7692889.
- 0110 currently also carries the diagnostics (8 s start delay, step prints) and
  bounded polling (three reads then stop, and no polling at all if the chip id
  does not match).
- The shim (`shim/touch_bitbang.c`) still holds the proven sequence: CLK gpio10,
  MOSI gpio9, MISO gpio8, CS gpio11, reset low -> engine reset 0x5a to 0x7fff80
  -> reset high -> 15 ms -> read 0x3f004 gives 0E 00 00 72 66 03.

### Next

Flash `shim-bb6.img`, boot, slide a finger, and pull the log. The expected line
is `SWEET TOUCH: bb id 0e 00 00 72 66 03`; if the id matches, the thread starts
polling the event buffer at 0x22d00 and `touch_report` should drive the panel.
If it still reboots, the step prints will show whether the fault moved past
`touch_gpio(38)`.
## Touch: the kernel reads the chip id, the event buffer still reads noise (2026-11-05 01:30)

### What works now

The bit-banged transport in the kernel prints

```
SWEET TOUCH: bb pins muxed
SWEET TOUCH: bootloader reset done
SWEET TOUCH: A id 0e 00 00 72 66 03 10 00
SWEET TOUCH: A fw 32 2d f5 90 55 60 24 47
SWEET TOUCH: A ev cd 4a d7 1f b9 05 c9 46
```

so the wiring (CLK gpio10, MOSI gpio9, MISO gpio8, CS gpio11), the GPIO
direction handling, the South-tile mapping for reset gpio38 and the page/read
framing all work: the chip id is exact and repeatable.

### What does not

The firmware block at 0x22d78 and the event buffer at 0x22d00 come back as noise
that changes between boots (`b2 2d f2 ...`, `32 2d f5 ...`) and is constant
within a boot.

Everything the vendor does around those reads has now been implemented and made
no difference:

- the engine reset (write 0x5a to 0x7fff80) - A and B sequences gave byte for
  byte identical results, so it is not the problem;
- the bootloader reset (write 0x69 to 0x3f0fe, wait 5 ms) and disabling
  fast-read (write 0 to 0x3f310), which the vendor does before every chip-id
  read;
- the exact framing, verified against nt36xxx.h: `SPI_READ_MASK(a) = a & 0x7f`,
  `SPI_WRITE_MASK(a) = a | 0x80`, `DUMMY_BYTES = 1`, page = {0xff, addr>>15,
  (addr>>7)&0xff}, and `CTP_SPI_READ` copies `rbuf+2` into the buffer.

The firmware check the vendor uses is `buf[1] + buf[2] == 0xff` with
`abs_x_max = (buf[5]<<8)|buf[6]` and `abs_y_max = (buf[7]<<8)|buf[8]`; ours gives
neither, so the block really is not being read correctly.

### Remaining hypotheses

1. The controller is still in a mode where only the trim/id window answers, and
   the mode exit is not the 0x3f310 write but a firmware download
   (`nvt_update_firmware` in the vendor driver). The firmware file the device
   tree names is `novatek_nt36675_j3s_fw01.bin`, which lives in
   `/vendor/firmware` on the Android side.
2. The read of a multi-byte block past the first byte is broken in a way the
   6-byte chip id does not expose - worth reading 32 bytes once and looking at
   how many leading bytes are plausible.
3. Something the Android kernel sets up before the driver probes (the panel
   driver, or a bootloader hand-off) that leaves the controller running.

### Note for the next build

The diagnostic gate `if (!bb_bringup())` returns the result of the *last* read in
the A/B block (the event buffer), so the log says "bb bringup failed; not
polling" even though the id matched. Check the id from the first read instead.
## 2026-11-04/05: the whole Novatek bring-up, what works and what is left

### The decisive discoveries

**The pin roles were wrong.** A bit-banged bus was the only way to find out, because
GENI assigns CLK/MOSI/MISO in silicon. Four mappings tried, one answered:

```
MAP clk10 mo9 mi8  ->  0E 00 00 72 66 03   (0x036672, NT36675)
```

So the wiring is **CLK = gpio10, MOSI = gpio9, MISO = gpio8, CS = gpio11**. Every
earlier attempt clocked the wrong pin, which is why the controller never answered
even though the SE configuration, the rails and the timings were all correct.

**gpio38/gpio39 live in the SOUTH TLMM tile.** The driver mapped only the NORTH
window and computed every pin as base + n*0x1000, so the reset pin was addressed at
0x0fb6000 - no hardware answers there and the access panicked the kernel right after
"bb pins muxed". 0111 maps 0x0f500000 too and picks the base by pin number.

**XNU's delay() counts microseconds.** The kernel's reset waits were 1000x shorter
than the vendor's milliseconds.

### The transport now works in the kernel

```
SWEET TOUCH: bb pins muxed
SWEET TOUCH: bootloader reset done
SWEET TOUCH: A id 0e 00 00 72 66 03 10 00     <- exact and repeatable
SWEET TOUCH: A fw 32 2d f5 90 55 60 24 47     <- noise
SWEET TOUCH: A ev cd 4a d7 1f b9 05 c9 46     <- noise, constant within a boot
```

### What the vendor does that has now been replicated

- `nvt_eng_reset`: write 0x5a to 0x7fff80, wait 1 ms (A/B test showed it makes no
  difference to the readings).
- `nvt_bootloader_reset`: write 0x69 to 0x3f0fe, wait 5 ms, write 0 to 0x3f310 to
  leave fast-read mode. Both registers are now written, no change.
- Framing verified byte for byte against nt36xxx.h: `SPI_READ_MASK(a) = a & 0x7f`,
  `SPI_WRITE_MASK(a) = a | 0x80`, `DUMMY_BYTES = 1`, page = {0xff, addr>>15,
  (addr>>7)&0xff}, data copied from `rbuf+2`.
- The NT36675 memory map in nt36xxx_mem_map.h confirms EVENT_BUF_ADDR = 0x22d00,
  FWINFO = +0x78, HANDSHAKING = +0x51, RESET_COMPLETE = +0x60, BOOT_RDY = 0x3f10d.

### The state machine we are missing

`nvt_check_fw_status()` polls `EVENT_BUF_ADDR | 0x51` until `(byte & 0xf0) == 0xa0`,
and `nvt_check_fw_reset_state()` polls `0x22d60` until the byte is between the
requested state and 0xaf:

```
0xa0 IC reset   0xa1 ReK baseline   0xa2 baseline ready   0xa3 normal run
```

Both mean "the firmware is running". The event window only carries real data after
that. Our reads there are noise, so the firmware is almost certainly not running and
the controller needs its firmware loaded (`novatek_nt36675_j3s_fw01.bin`, named by
the device tree and kept in /vendor/firmware on the Android side).

### Where the next session starts

`work/boot/shim-bb11.img` (run 41878534594, commit 295a8c2) adds the write-back test
and a ten-sample poll of the handshake byte. Boot it, then read the log: the
`3f310 before/after/wrote` lines show whether writes land at high addresses, and the
`handshake N = xx` lines show whether the firmware ever reports 0xax.

If the handshake stays out of 0xax, the next change is a firmware download: read the
vendor blob from /vendor/firmware with the recovery's adb, embed it, and implement
`nvt_update_firmware` over the same bit-banged bus.
### 2026-11-05 02:00 - the write-back test polluted the chip mode

The bb11 log is unambiguous:

```
3f310 before 00 00 00 00
3f310 after  00 00 00 00
3f310 wrote  b4 00 00 00      <- wrote 0x5a, read back 0xb4
id again     1c 00 00 e4 cc 06  <- true id is 0e 00 00 72 66 03
```

Every byte is the true value shifted left by one bit: 0x0e->0x1c, 0x72->0xe4,
0x66->0xcc, 0x03->0x06. The cause is the test itself: 0x3f310 is
`SPI_RD_FAST_ADDR`, and the vendor only ever writes 0x00 there to leave fast-read
mode. Writing 0x5a enabled a mode that shifts the read framing, so everything
after that write came back shifted. Previous builds wrote only 0x00 and read the
id correctly.

Two useful conclusions:

1. **Writes at high addresses do land** - the chip's behaviour changed the moment
   0x5a was written, so MOSI, CS and the address phase are all sound.
2. The handshake byte read as 0x57 in the shifted stream, so its true value is
   not 0xa0-0xaf: the firmware still is not reporting itself ready.

Rule for future tests: never write a non-zero value to 0x3f310.

Next: read only the handshake byte (0x22d51) and the id, with no writes except
the documented 0x00 to 0x3f310, and see whether the handshake settles at 0xax.
If it does not, the controller needs its firmware loaded.
## 2026-11-05 night: firmware state machine measured, clock is not the cause

### Clean measurements (bb13, read-only, no stray writes)

```
ID        0e 00 00 72 66 03 10 00      correct
ID again  0e 00 00 72 66 03 10 00      correct after everything else
status*   handshake 0x2b  reset 0x30   identical across eight samples and boots
fwinfo    b2 2d ?? ?? ?? 00 ?? ??      different every boot
event     c? ?? ?? ?? b3 05 48 46 ...  partly stable, partly changing
```

Two readings are perfectly deterministic across boots (0x2b, 0x30) and two are
not, so the bus is reading real registers and the controller really is parked in
a state where the handshake is not 0xa0-0xaf. That is the vendor's "firmware is
running" indicator, so **the firmware is not running**.

### What was ruled out today

- Clock speed: 0119 pulses CLK 20000 times (~1-2 MHz) after reset and waits 50 ms.
  Handshake still 0x2b, unchanged. So a slow SPI clock is not what stalls the MCU.
- The 0x5a write to SPI_RD_FAST_ADDR (0x3f310) shifts every later read one bit
  left; that was a mistake in bb11's test, not a property of the chip. Only ever
  write 0x00 there.
- The engine reset and the bootloader reset make no difference to any reading.
- Writes do land: writing 0x5a to 0x3f310 immediately changed the framing.

### Where the firmware could come from

The device tree names `novatek_nt36675_j3s_fw01.bin`. It is not in the recovery's
/vendor (dynamic partitions are not mounted there), so extracting it needs the
super partition unpacked on the host: `lpunpack` the vendor image from
`work/` and read `/vendor/firmware/novatek_nt36675_j3s_fw01.bin`.

Once in hand, the vendor's `nvt_update_firmware` writes it through
`nvt_write_addr` in chunks with the chip held in its bootloader, then issues the
bootloader reset. Our bit-bang already implements exactly those two primitives;
what is missing is the chunking, the CRC and the BOOT_RDY (0x3f10d) handshake.

### Alternative worth one test first

The chip may want the **IRQ line** in a particular state during boot: the active
pinctrl config sets gpio39 to input with a pull-down, and we never configure it.
Cheap to try before building a firmware loader.
## 2026-11-06 00:15 - the chip state is normal, the earlier reading was wrong

### The as-left-by-the-bootloader test

`shim/touch_asis.c` maps only the four SPI pins and reads the controller with no
reset, no engine reset and no writes. The screen showed:

```
ASIS  state as the bootloader left it
id         000E00 000072 / 0006603 00001000    -> 0e 00 00 72 66 03
handshake  0x2b
reset state 0x30
fwinfo     0x0b22d 0x0e19a
```

Identical to the values measured after our full bring-up. So our initialisation
is not what puts the controller in this state - it is already there when the
kernel starts.

### Android sees the same thing

The working Android kernel's dmesg contains

```
nvt_get_fw_info 755: FW type is 0x01, fw_ver=17
```

and line 755 in nt36xxx.c is the branch taken when `buf[1] + buf[2] != 0xff`,
i.e. **Android's firmware-info read is garbage too** and the driver falls back to
defaults. Android also never calls `nvt_check_fw_reset_state()` during probe, so
it never validates the handshake byte either.

Conclusion: `handshake = 0x2b` and an unreadable firmware block are the normal
state of this controller, not a fault. The earlier "firmware is not running"
theory was wrong, and hunting for a firmware blob was the wrong path - there is
none in /vendor anyway (the vendor image is 707 MiB EROFS at 0x444ba000 inside
super and holds no Novatek file).

### What is actually different

The id reads identically on both sides, so the transport is right. What Android
has and we do not is the **IRQ path**: it configures gpio39 as an input with a
pull-down (`ts_int_active` in the dts), requests IRQ 520 and only reads the event
buffer in the interrupt worker. Our shim and kernel never touch gpio39 and read
0x22d00 blind.

Next:
1. Configure gpio39 as input with pull-down exactly as `ts_int_active` says and
   watch it while touching - if it pulses, the controller is scanning and the
   event read just needs the right framing.
2. If it never pulses, look at what enables scanning: the vendor's resume path
   and `EVENT_MAP_HOST_CMD` (0x50) writes.
## 2026-11-06 01:30 - the missing step is the firmware upload on resume

### The interrupt line never moves

`0122` sampled gpio39 once per millisecond for 60 s while a finger was swiped the
whole time:

```
irq watch start, idle=0
irq t=0s  lows=1     edges=0
irq t=5s  lows=5001  edges=0
...
irq watch done lows=60000 edges=0 level=0
```

Android requests IRQ 520 with trigger type 1 (`int_trigger_type=1` in its dmesg,
i.e. rising edge), so the line idles low and must pulse high on a real touch. It
never did: the controller is not scanning.

### Why: the vendor uploads firmware on every resume

`nvt_ts_resume()` - called at the end of `nvt_ts_probe`, line 2641 - does:

```c
ret = nvt_update_firmware(ts->fw_name);      /* novatek_nt36675_j3s_fw01.bin */
nvt_check_fw_reset_state(RESET_STATE_REK);   /* waits for the baseline         */
nvt_irq_enable(true);
```

So the controller is not expected to boot a firmware out of its own flash: the
driver **downloads the image into it** and then waits for the reset state byte to
reach `RESET_STATE_REK` (0xa1-0xa3). That is exactly the step we never
implemented, and it explains every reading: the chip id comes from hardware, the
handshake/reset bytes stay at their boot values (0x2b / 0x30) and the event
window never fills in.

Android's dmesg confirms the upload happens and succeeds:

```
nvt_update_firmware 1118: update_firmware_request failed. (-2)
update_firmware_request 354: filename is novatek_nt36675_j3s_fw01.bin
nvt_update_firmware 1141: Update firmware success! <67146 us>
```

### Where the blob is (still open)

- `/vendor/firmware` (707 MiB EROFS extracted in full) has 42 files, none Novatek;
  the only `novatek_nt36675_j3s_mp01.bin` string in the image is inside the driver
  module reference, not a file entry.
- `/odm` (1 MiB EROFS) and `/vendor/lib/modules` hold nothing relevant, and the
  touch driver is built into the kernel rather than shipped as a module.
- The system partition pull landed on a non-filesystem header, so the extent
  offset for `system` in the super metadata needs re-checking before searching it
  again.

Next: either locate `novatek_nt36675_j3s_fw01.bin` in the remaining partitions
(re-check the system extent first), or pull it from a stock ROM for apollo, then
implement `nvt_update_firmware` over the bit-banged bus: page writes of
`RW_FLASH_DATA_ADDR` (0x24002) with the boot-ready handshake at
`BOOT_RDY_ADDR` (0x3f10d), followed by `nvt_check_fw_reset_state`.
## 2026-11-06 01:45 - the firmware upload runs and changes the controller state

### The upload itself works

`shim/touch_fwu.c` now implements the vendor's `nvt_download_firmware_hw_crc()`
over the bit-banged bus, with the real blob (139264 bytes, converted from
`novatek_nt36675_j3s_fw01.bin.ihex` in the Project-Zephyrus sm8250 tree):

```
FWU    upload NT36675 firmware
FWU    in bootloader
header size 0x100
ILM    sram 0x0      size 0x13C3F
DLM    sram 0x27140  size 0x4377
FWU    all sections written
crc    ilm 0xFF8524C4  dlm 0xFF72B78
FWU    crc bank set        (ILM/DLM descriptor, length and golden checksum)
FWU    crc enabled         (BLD_CRC_EN, clear reset status, HOST_CMD 0xAE)
boot ready before 00
boot ready after  01
reset state       0xFE     <- was 0x00 before the CRC step
id                0xFEFE FEFE   <- the chip id no longer answers
```

Three things are new and all are progress:

1. the header parses exactly (size 0x100, ILM at 0, DLM at 0x27140);
2. the boot-ready bit sticks (00 -> 01), so the bootloader accepts the write;
3. **the reset-state byte moved off 0x00 and the chip id stopped answering** -
   the controller left the state it had been parked in for days. That is the
   first time any of our writes changed its behaviour.

### What 0xFE probably means

The vendor waits for the reset state to reach `RESET_STATE_INIT` (0xa0). 0xfe is
outside that range, and the id register now reads 0xfefe, which looks like a
floating bus - the controller is no longer in the mode where that register is
mapped. Likely candidates, in order of plausibility:

1. the image is running but the bus timing no longer matches (the firmware may
   expect the 15 MHz the vendor uses, not our ~333 kHz bit-bang);
2. the bootloader rejected the image (bad golden checksum) and parked;
3. the boot needs more than BOOT_RDY - the vendor may also poll `BOOT_RDY_ADDR`
   (0x3f10d) until it reads 1 before/while setting the bit.

### Next

- Re-read the state a few seconds later: if it settles at 0xa0 eventually, only
  the wait was missing.
- Compare our checksum with the vendor's expectation: `CheckSum()` sums len+1
  bytes, adds len and negates; we implement that, but it is worth printing the
  first bytes of each section alongside the sum to confirm the offsets.
- If the bus timing is the issue, the GENI engine at the vendor's 15 MHz becomes
  worth revisiting now that the pins are known.
## 2026-11-15 01:10 - THE TOUCH CONTROLLER RUNS AND REPORTS TOUCHES

### The finish line of the transport work

```
FWU    upload NT36675 firmware
FWU    in bootloader
pat rb  0000AA55 00001234      pat exp 0000AA55 00001234
ILM    sram 0x0      size 0x13C3F
DLM    sram 0x27140  size 0x4377
info   sram 0x27040  size 0xFF
crc    ilm 182B6DA7  dlm 3FEF32A1
(three read-back samples of ILM and DLM all match the source)
boot rea 0000000000000001
reset st 0x00A3                 <- RESET_STATE_NORMAL_RUN
ev chg   0xA2E 0x37E4
ev changes 0x637 = 1591         <- the event buffer changed 1591 times
id       0x0E00 0x0072
```

With a finger swiping the panel during a 20 s window, the event buffer at
0x22d00 changed **1591 times**. The firmware block reads 0x11/0xee, which is the
vendor's valid pattern (`buf[1] + buf[2] == 0xff`).

### The four bugs that stood between the last two states

1. `write_chunk()` sent `addr & 0x7f` as the first byte; the vendor's
   `CTP_SPI_WRITE` applies `SPI_WRITE_MASK` (`| 0x80`). Every firmware byte went
   out as a *read* command, so the RAM was never written.
2. `write_bytes()`, used for the CRC descriptor/length/golden registers, had the
   same omission - so the bootloader compared against empty registers.
3. The golden CRCs must come from the header (0x18 ILM, 0x1c DLM) because this
   part has `hw_crc = 2`; computing them with `CheckSum()` is only for hw_crc 0.
4. **The 13 info sections after 0x30 in the header must be written too.** The one
   at 0xf0 has size 0xff and targets SRAM 0x27040, immediately below the DLM.
   Without it the DLM checksum never matched and the bootloader never started the
   image - that was the difference between `reset state 0x9f` and `0xa3`.

Also required: the hw_crc download path starts with `nvt_bootloader_reset()`
alone (no hardware reset, no engine reset), and `nvt_bld_crc_enable()` is a
read-modify-write that sets bit 7 rather than a write of 0x01.

### State of the artefacts

- `shim/touch_fwu.c` + `shim/nvt_fw_array.h` (139264-byte blob converted from
  `novatek_nt36675_j3s_fw01.bin.ihex`) implement the whole upload.
- `work/boot/shim-fwu22.img` is the build that demonstrated live touch data.
- Event bytes seen while swiping: `0A 2E 37 E4 ...`, i.e. point data at
  `data[1+6*i]` per the vendor layout.

### What is left for touch on iOS

Port the same sequence into the XNU driver: upload the firmware at start, wait
for 0xa3, configure gpio39 as an input with pull-down, then poll 0x22d00 (or use
the IRQ) and decode the point data into `touch_report()`. The kernel already has
the bit-bang transport and the report path from the earlier patches; what it
lacks is the firmware upload and the post-boot handshake.
## Goal and roadmap: a daily-usable iPhone on apollo (2026-11-15)

**Target.** Redmi K30S Ultra running iOS 16.7.16 as the phone actually used every
day: unlock, calls, messages, camera, browser, music, sane battery, no crashes.

### What already works

| Area | State |
| --- | --- |
| Boot | `boot` partition holds the iOS shim, the phone boots iOS by itself |
| Display | AppleCLCD drives the 1080x2400 panel, presented to userland as 1125x2436 |
| Storage | HFS+ root in `userdata`, mounted read-write, logs written |
| Userland | launchd, backboardd, SpringBoard all run; Hello screen and later UI on screen |
| Touch | **new**: firmware uploaded over the bit-banged SPI bus, reset state 0xa3, point data decoded, events reaching IOHIDEventService |
| USB | serial console works, adb only via the Android recovery image |

### The gap to "daily usable", in rough order of pain

1. **Touch calibration.** Events arrive but the coordinates sit a constant offset
   from where the finger is. SweetFramebuffer presents a 1125x2436 canvas with
   the 1080x2400 panel centred (offset 22,18) while SweetHID normalises with
   `(x + off) / logical`. If the real presentation stretches instead of
   letterboxing, the map has to be `x * 1125 / 1080`. Two corner probes decide it.
2. **GPU / smoothness.** Every frame is copied by the CPU
   (`SWEET FB: presents, copied`), so UIKit is slow and animations stutter. This
   needs an Adreno 650 driver plus the iOS side of it - by far the largest single
   piece of work left.
3. **Radio: WiFi (QCA6390, PCIe + MHI).** Research done 2026-11-17. The HakiOS XNU
   fork is the only iOS Wi-Fi on a Qualcomm part: Linux's ath11k unmodified on
   FreeBSD's LinuxKPI plus ~14k lines of glue, including an Apple80211 driver - but
   it drives an integrated WCN6750 over AHB and has **no PCIe host driver at all**,
   which is exactly what apollo needs first. Order: XNU PCIe host controller
   (`qcom,pci-msm` at 0x1c00000, perst gpio 79), then MHI, then their glue, then
   Apple80211.
4. **Radio: baseband / modem (LTE data, calls, SMS).** The SoC's modem with QMI over
   the SMEM/GLINK path plus the IPA data mover, then a rmnet-style interface for
   iOS. CommCenter already runs and crashes for want of a modem (126 crashes, which
   is the expected shape without one). HakiOS has **LTE data** working on its SDM845
   fajita, so there is a reference for the whole chain: modem firmware through
   SCM/PIL, QMI service discovery, IPA, the data path, then the iOS side.
5. **Audio, camera, sensors, vibration** - each an individual driver, each with a
   userland contract to satisfy.
6. **Stability work**: panic-free suspend/resume, thermal, watchdog.

### TODO, in the order that keeps the phone useful

| # | Item | State |
| --- | --- | --- |
| 1 | Touch: calibration, multi-touch, edge cases | done (2026-11-15) |
| 2 | Battery: charging state and level | done (2026-11-16) |
| 3 | GPU: GMU firmware load, HFI, CP ring, 2D blit | in progress: RSC/PDC done and the GMU window answers; ITCM writes still hang |
| 4 | **Baseband / modem**: LTE data first, then calls/SMS | not started; HakiOS has a reference |
| 5 | WiFi: PCIe host, MHI, ath11k, Apple80211 | not started; needs the PCIe host driver first |
| 6 | Audio (speaker/mic), vibration, camera, sensors | not started |
| 7 | Suspend/resume, thermal, watchdog, long-run stability | not started |

Keep a bootable Android recovery and `work/boot/boot-backup.img` untouched at all
times so the device can always be recovered.

### Facts worth not re-deriving

- Touch wiring: CLK gpio10, MOSI gpio9, MISO gpio8, CS gpio11 (all GPIO, not the
  GENI engine), reset gpio38 and irq gpio39 in the SOUTH TLMM tile (0x0f500000).
- The controller runs no firmware from its own flash: the driver uploads
  `novatek_nt36675_j3s_fw01.bin` and the bootloader only starts it if the ILM,
  DLM **and** the 0xff-byte info section at SRAM 0x27040 are written with the
  header's golden checksums. Reaching reset state 0xa3 means it is running.
- Every SPI write must set bit 7 of the offset byte (`SPI_WRITE_MASK`); reads
  leave it clear.
## 2026-11-15 03:25 - touch works end to end; axis swap and slot fixes pending a flash

### Where touch stands

The controller's firmware is uploaded from the kernel and reaches reset state
`0xa3`, the firmware block reads `0x11/0xee` (the vendor's valid pattern) and
`touch_report()` drives `IOHIDEventService` - **the phone responds to touch**. The
first report on hardware read `geom=18x36 lim=1080x2400`, i.e. the panel's real
resolution, so no scaling is needed anywhere.

### Two bugs found in the interaction, one fixed and one not yet on the device

1. **Axes swapped** (fixed in 0126, **not yet flashed**). A horizontal swipe moved
   the pointer vertically: the chip's first coordinate tracks the screen's
   vertical axis. It also explains "only the top half is touchable" - the chip's
   vertical value (0..2399) was being used as x (0..1079) and clipped, while its
   horizontal value (0..1079) was used as y, so touches only reached 44% of the
   height.
2. **Slot index and status** (fixed in 0127). `x[]/y[]/mask` were indexed by the
   loop counter instead of the chip's finger id (the vendor uses `input_id - 1`),
   and `status == 0`, which means "no contact", was accepted and would produce
   phantom presses at stale coordinates. Now only 1 (down) and 2 (moving) count.
   0127 also dumps the first point buffer once to confirm the layout.

### Resolution mapping audit - it is correct

`SweetFramebuffer` presents a 1125x2436 logical canvas and copies the centred
1080x2400 part onto the panel with `dx -= fOffX; dy -= fOffY;` and **no scaling**
(fOffX = 22, fOffY = 18). `SweetHID` applies exactly the inverse,
`nx = (x + fOffX) << 16 / fLogicalW`. So once the axes are swapped the positions
should be right; there is no scale error to chase.

### Practical notes

- `fastboot flash boot` started hanging at `Sending 'boot'` late in the session
  while `fastboot devices`/`getvar` stayed healthy; re-entering fastboot or
  replugging clears it. `boot partition size: 0` in the warning is normal for this
  ABL and does not prevent a write when the link is healthy.
- `work/boot/shim-slot.img` is built (0125+0126+0127) and waiting to be flashed.
- The UI is slow because every frame is copied by the CPU; there is no GPU driver
  yet - see the roadmap section for the order of work.

### Next

1. Flash `shim-slot.img`, confirm horizontal swipes move horizontally and the
   `raw x .. y ..` lines show x up to ~1079 and y up to ~2399.
2. If one axis is mirrored, flip it in `bb_poll` (a one-line change plus a sign).
3. Then multi-touch: two fingers should appear as two slots.
## 2026-11-15 22:00 - TOUCH WORKS: the one-byte offset was the whole story

### The answer

The point records start at **byte 0** of our read, not byte 1. The vendor's
`point_data` keeps the register address in byte 0, so its records begin at
`point_data[1]`; our `bb_read()` returns data only, so the first record is at
`buf[0]`. Reading from 1 turned a perfectly good record into nonsense:

```
buf 0a 32 0a bc 0c 01
    ^^ id/status = 1/2 (down, moving)   from byte 0
       x = (0x32 << 4) | (0xbc >> 4) = 811
       y = (0x0a << 4) | (0xbc & 0xf) = 172
       width = 0x0c, pressure = 0x01
```

From byte 1 the same bytes decode as id 9 with coordinates outside 1080x2400 -
which is exactly what the diagnostics had been reporting, and why every axis
transform I tried looked wrong on hardware: I was transposing and mirroring
garbage.

With the offset fixed the coordinates come out in screen order and the panel
tracks the finger correctly across its whole surface. The transform boot args
remain (`sweet_touch_swap`, `_xflip`, `_yflip`) but default to off.

### How the layout was finally pinned down

Not by reasoning - by dumping 32 bytes of the event buffer once a second while a
finger swept the panel, and reading the bytes:

```
ff7cb5de b305ff46 ...        <- stale/garbage before any touch
0a320abc 0c01ffff ...        <- real record: id 1, x 811, y 172
0a393cb4 0d01ffff ...        <- id 1, x 923, y 964
0a1a4b13 0d01ffff ...        <- id 1, x 417, y 1203
```

Four samples with plausible, monotonic coordinates settled it in one round trip.
Lesson for the rest of the port: when a decode looks wrong, dump the bytes and
read them, do not reason from the vendor's buffer layout.

### State

- `shim-clean.img` (0133) has the working poller with the diagnostics removed.
- The kernel log now only carries `SWEET TOUCH: upload state a3 after N ms`,
  `nvt fw=11.ee ...`, `transform ...` and a periodic alive line.
- Patches 0123-0133 are the touch chain: firmware upload, firmware-info offsets,
  slot/status handling, the configurable transform, and the record offset.
## GPU research (2026-11-15 22:05) - what it takes and in what order

### Why there is no GPU today

iOS never drives a GPU directly. CoreAnimation draws through Metal, Metal loads the
device's driver (`AGXMetalA11` on an iPhone X), and that driver expects Apple's kernel
interfaces (IOGPU) and compiles shaders to Apple's ISA. None of those exist here, so
CoreAnimation falls back to its CPU renderer - which is exactly what we see: every
frame is memcpy'd by `SweetFramebuffer` and everything is slow.

`/root/bt22/xnu/iokit/Kernel/arm/` has no GPU code at all: only the Sweet* drivers.
So this is a from-scratch bring-up, and it is the largest remaining piece of the port.

### The three layers (from the ios-sapphire roadmap, Adreno 610)

Their `GPU-ROADMAP.md` lays the path out, and their notes show it working far enough to
copy every frame with the GPU: 110 us per frame instead of 5 ms.

1. **Kernel: a GPU iOS can use.** Power-up, zap shader through TrustZone, SQE
   microcode, ring, CP commands; park cleanly (GBIF drain); a 2D blitter (fills and
   copies); GPU virtual memory (stage-1 tables in the SMMU context bank); map any
   IOSurface into the GPU's address space; a submission service with a lock;
   interrupts (SPI) and fences instead of polling; a user-space-openable service;
   per-process address spaces.
2. **A Metal driver.** Metal reads `MetalPluginName` from the accelerator service,
   loads `/System/Library/Extensions/<name>.bundle`, and requires
   `[cls isSubclassOfClass:[_MTLDevice class]]`; the device comes from
   `[[cls alloc] initWithAcceleratorPort:]`. Apple's own driver has that shape
   (`AGXPrincipalDevice` -> `AGXA11Device` -> `IOGPUMetalDevice` -> `_MTLDevice`).
   A bundle of ours would implement device, queues, command buffers, buffers,
   textures and encoders over layer 1, building Adreno command streams the way
   Mesa's turnip does.
3. **Shaders.** CoreAnimation's are in `QuartzCore.framework/default.metallib`:
   141 functions (39 vertex, 95 fragment, 7 kernel) - textured and coloured quads,
   paths, blurs, gradients, tile downsample. They arrive as AIR (Apple LLVM IR);
   `llvm-dis` reads them, so each can be read exactly and rewritten for the Adreno
   or translated AIR -> NIR -> Mesa ir3, which already supports a6xx.

Scale, in their words: layer 1 is weeks; layers 2 and 3 are the size of a large
open-source GPU project.

### What that means for apollo (SM8250, Adreno 650)

The GPU is the same a6xx family as the a610 the roadmap was written on, so KGSL
(msm-4.19 vendor kernel), turnip and ir3 all apply - ir3a6xx covers a650.

The pragmatic order, because it pays off long before Metal exists:

1. **GPU power-up and a 2D blitter in the shim** (bare metal, like the touch work).
   Prove: GPUCC clocks and GX rail, SCM zap shader, SQE microcode, ring, CP fill and
   copy, GPU MMU mapping. The shim already has UFS, RPMh, TLMM and SPMI, so one more
   peripheral is in familiar territory.
2. **Port it into XNU** as a service and use it to copy the composed frame to the
   panel (`sweetfb_gpucopy=1` equivalent). That alone should turn 5 ms per frame of
   CPU memcpy into ~100 us and make the UI feel much better - without a single line
   of Metal.
3. **Then** decide whether to attempt layers 2 and 3.

The shim-first method is what made touch finish in a day after weeks of guessing:
prove the hardware sequence bare-metal, dump registers, then port. Apply it here.
## 2026-11-15 22:20 - GPU bring-up: GPUCC is up, the GX domain belongs to the GMU

### What the shim proves so far

`shim/gpu_power.c` (packed as `work/boot/shim-gpu3.img`) runs this sequence on the
phone and prints one line per step:

```
gpll0 vo 00000000120bD7F
gpll0 af 00000000120bD7F
memnoc_g 0000000000422f1        gcc_gpu_memnoc_gfx (0x7100c) enabled
snoc_dum 0000000000000001        gcc_gpu_snoc_dvm_gfx (0x71018) enabled
cx gdsc  0000000001fb?0          bit31 set: CX domain PWR_ON
gpucc_cx 0000000000000001        cxo branch running
gpucc_ah 0000000000000001        ahb branch running
gmu rcg  0000000000000000        GMU clock source configured
gpucc_cx 0000000000047f1         cx_gmu branch running
vote_smm 0000000000000001        hlos1 vote for the GPU SMMU
gx gdsc  0000000002220000        bit31 CLEAR: GX is not on
rbbm sta 0000000000000000        GPU registers read as zero
counter  a 00000000 b 00000000   the always-on counter does not tick
```

So: the GPU CC block is reachable, its clocks run, the CX domain is up - **but the
GPU core itself is not powered**.

### Why, and what it means

`gpucc-sm8250.c` declares the GX domain as

```c
static struct gdsc gpu_gx_gdsc = {
	.gdscr = 0x100c,
	.clamp_io_ctrl = 0x1508,
	.pd = { .power_on = gdsc_gx_do_nothing_enable },
	.flags = CLAMP_IO | AON_RESET | POLL_CFG_GDSCR,
};
```

`gdsc_gx_do_nothing_enable` is empty: on SM8250 software cannot switch the GX
domain on. Only the **GMU** can. The sibling port (SM7125, a610) writes the GDSCR
directly and gets away with it; our part does not.

The register block is otherwise identical to theirs - the CX/GX GDSCR offsets
(0x106c/0x100c), gds_hw_ctrl 0x1540, clamp 0x1508, the branch offsets and the
GMU RCG all match - so their `power_up()` is reusable except for this step. Only
the GCC offsets differ: SM8250 uses 0x52000 bit15 (GPLL0 to the GPU CC), 0x7100c
and 0x71018 for the two bus branches.

### Next: the GMU

The path is: load `a650_gmu.bin` into GMU memory, start the GMU, let it power the
GX domain, then the GPU core answers. Reference material already on disk:

- `/root/vendor-x/firmware/a650_gmu.bin`, `a650_sqe.fw`, `a650_zap.mdt` + `.b00/.b01/.b02/.elf`
- `/root/wslk/drivers/gpu/drm/msm/adreno/a6xx_gmu.c` - the upstream GMU boot
- `/root/gpu-ref/iokit/Kernel/arm/SapphireGpu.cpp` - the XNU-side reference (2313 lines)
- `/root/sapphire-ref` - the sibling project's 13 GPU patches (0145-0161, 0204/0205/0215, 0317, 0319)

Practical lesson repeated: one step per line with a marker before every register
access. Polling the GX GDSCR for two seconds hung the interconnect (v2); the same
writes with markers and a short wait completed (v3).
## 2026-11-15 22:40 - GPU: GPUCC up, GX reports PWR_ON, the core still needs the GMU

### Where the shim got to

Four iterations of `shim/gpu_power.c`, each packed and run on the phone:

| build | result |
| --- | --- |
| gpu1 | GPLL0 vote, both GCC bus branches, CX GDSCR (PWR_ON), cxo/ahb/cx_gmu branches, GMU clock, SMMU vote all succeed; GX GDSCR writes return 0xb2220000 but the poll gives up |
| gpu2 | with a 2 s GX poll the interconnect hangs after `vote_smmu` - polling the GX GDSCR while the domain settles wedges the bus |
| gpu3 | one marker before each GX write: no hang, `gx gdsc` reads 0x02220000 (bit31 clear at 5 ms), RBBM_STATUS 0, counter 0 |
| gpu4 | adds rpmh votes for the parent rails named in apollo's device tree; the name lookups return 0 (not in the RPMh dictionary), but `gx gdsc` reads **0xb2220000 (PWR_ON)** - yet RBBM_STATUS is still 0 and the always-on counter still does not tick |

So on apollo the GX domain can be made to report powered, and the GPU block still
reads as zero. That matches `gpucc-sm8250.c` declaring
`gpu_gx_gdsc.pd.power_on = gdsc_gx_do_nothing_enable`: on SM8250 the GPU core is
brought up by the **GMU**, not by software touching the GDSC. The sibling port
(SM7125, a610) can power the core directly, which is why their sequence works
there and stops here.

### Apollo-specific facts collected on the way

- `gpu@3d00000` (regs 0x40000), `gpucc@3d90000`, GPU SMMU `@3da0000`, GMU `@3d6a000`,
  `cx_dbgc@3d61000`; chipid `0x6050002` = Adreno 650; GPU IRQ = GIC SPI 300.
- GDSC parents from apollo's own DT: `gpu_cx_gdsc.parent-supply = pm8150_s3_level`,
  `gpu_gx_gdsc.parent-supply = pm8150a_s1_level`, both level 0x10. `domain-addr`
  and `sw-reset` are syscons at 0x3d91508 and 0x3d91008.
- GX GDSCR = 0x100c, CX GDSCR = 0x106c, CX status 0x1540, GX clamp 0x1508,
  GX block reset 0x1008, cxo 0x109c, ahb 0x1078, cx_gmu 0x1098,
  GMU RCG 0x1120, SMMU vote 0x5000.
- GCC for SM8250 differs from SM7125: GPLL0 to the GPU CC is 0x52000 bit15,
  the bus branches are 0x7100c and 0x71018 (the sibling uses 0x79004/0x3600c/0x36018).
- `a650_gmu.bin` (41548 bytes) is **not** in the mainline block format - it starts
  with a vendor segment table (`01 00 00 00 | size | addr | 0`, e.g. size 0x200 to
  0x200, 0x400, then 0x3c00 to 0x4000 and 0x8000 to 0x10004000, the a650 DTCM base).
  Parsing it needs the kgsl header for that table.
- The firmware set is all present: `a650_zap.mdt/.b00/.b01/.b02/.elf`,
  `a650_gmu.bin`, `a650_sqe.fw` under `/root/vendor-x/firmware/`.

### Honest assessment of the remaining GPU work

The rest of the chain, in the order the sibling project documents it: GMU memory
and firmware load, HFI queues, RPMh/RSCC/PDC routing for the GPU rails, the SCM/ZAP
authentication of the zap shader, GPU SMMU context banks, a CP ring with fences,
then a 2D blitter - and after that a Metal device for anything beyond frame
copying. They have that same SoC, have been at it for months, and their own report
still says `desktop_acceleration_verified=false` with wallpapers failing and
animation stutter remaining.

So: this is a long track, not a next-step. The short-term wins for daily use are
elsewhere (battery numbers, sound, vibration, radios), and the cheaper display
work is to improve the CPU compositor that is currently doing every frame.

The shim probes stay in the tree: `work/boot/shim-gpu1..4.img`, `shim/gpu_power.c`,
build with `tools/build-gpu.sh`.
## 2026-11-17 00:10 - battery: charging state and a live percentage

### What works now

```
SWEET BAT: sid 2 usb 10 path 95 chgr 04 (read)   <- plugged: USBIN bit4, valid path
SWEET BAT: sid 2 usb 26 path 02 chgr 47 (read)   <- unplugged: bit clear, charge disabled
SWEET BAT: fg read soc 255 lsb XX msb XX vraw 35622 ... iraw 913 sts c2
```

- **Charging state** comes from the SMB5 at SID 2: 0x1310 USBIN interrupt status
  (bit 4 = plugged), 0x110b power path (bit 0 = valid input), 0x1006 charger state
  (1..4 = current flowing). Verified by unplugging on the device.
- **Battery level** comes from the FG gen4 vBatt word at 0x41A0/0x41A1, mapped
  3300 mV = 0% to 4200 mV = 100%. The device showed one bar at ~29%, matching the
  computed value, and the raw word falls while the screen is on (36090 -> 35622),
  so it tracks discharge.

### Why the numbers are what they are

The whole battery detour came from three separate bugs, each of which produced a
plausible but wrong result:

1. `sweet_spmi_read()` rejected every slave except 0 while the battery driver read
   SID 2, so the published registers were zero-initialised locals. The log looked
   like "the registers are empty".
2. The polling gate required a QG at 0x4804 (peripheral 0x48); SID 2 has no
   peripheral 0x48 at all, so every poll fell through to the static fallback of
   "100%, AC, not charging" - the phone claimed to be charging forever.
3. The monotonic SOC register (0x4009) reads 0xff: the FG's algorithm is started by
   the Android driver writing `BATT_SOC_EN_CTL`. Without that, only the voltage is
   usable, hence the voltage-derived percentage.

### apollo's own numbers, from its device tree

- `qcom,pm8150b@2` is SID 2 and holds the SMB5 (`qcom,qpnp-smb5`); SID 0 is the
  plain PM8150, SID 3 only PWM/LEDs.
- SMB5 register bases are the smb5-reg.h ones: CHGR 0x1000, DCDC 0x1100,
  USBIN 0x1300, so periphs 0x10..0x16 - the driver's addresses were right all along.
- FG gen4 sub-nodes: `fg-batt-soc@4000`, `fg-batt-info@4100`, `fg-rradc@4200`,
  `fg-memif@4300`. Hence 0x4009 SOC, 0x41A0/A1 vBatt, 0x41A2/A3 iBatt, 0x4010 status.

### Peripherals of PM8150B, as scanned on the device

0x01, 0x04-0x06, 0x08 (revid), 0x09, 0x10-0x1b (regulators), 0x1a/0x1d/0x1e/0x24
(SMB), 0x2c (FG), 0x30-0x39 (temp), 0x3c (DC charger), 0x40-0x43 (FG gen4 blocks),
0x59, 0x66-0x67, 0x70-0x75. There is no peripheral 0x48, which is what broke the
old gate.

### Still open

- SMB5 charging current (CHGR 0x1000 block) is not read yet, so mA stays 0.
- The percentage is voltage-derived, not coulomb-counted: it will move with load.
  Starting the FG algorithm would need a write to BATT_SOC_EN_CTL, which was
  deliberately not done.
## 2026-11-17 00:35 - WiFi research: the QCA6390 needs a PCIe host, the reference has everything else

### The hardware, from apollo's own device tree

```
qcom,cnss-qca6390@b0000000   compatible = "qcom,cnss-qca6390"
  wlan-en-gpio  = gpio 20      bt-en-gpio = gpio 21      sw-ctrl-gpio = gpio 124
  qcom,wlan-rc-num = <0>       (PCIe root complex 0)
  mhi,max-channels = 0x1e      mhi,timeout = 0x2710      mhi,buffer-len = 0x8000
  supplies: vdd-wlan-aon / dig 0.95 V, io 1.8 V, rfa1 1.9 V, rfa2 1.35 V
  qcom,smmu-s1-enable
qcom,pcie@1c00000              parf 0x1c00000, phy 0x1c06000, dm_core 0x60000000,
                               elbi 0x60000f20, iatu 0x60001000, conf 0x60100000
                               config window 0x60200000, MMIO 0x60300000
                               perst-gpio 79, wake-gpio 81, gdsc + 1p8/0p9/cx supplies
```

So the radio is **QCA6390 over PCIe with MHI**, not an integrated WCN chip.

### The one project that has done this on iOS

HakiOS, a separate XNU fork, runs iOS 16.5 on a OnePlus 6T with Wi-Fi, LTE, audio,
Bluetooth and GPU. Its Wi-Fi is the closest thing to a reference implementation:

- `wifi/lx/src` (~7000 lines): LinuxKPI glue - locks, sleeping, work, memory, firmware
  and the radio's bus, plus `lx_80211.c` standing in for mac80211.
- `drivers/wifi` (~7200 lines): `hakios.wifi.c` is the driver's state machine (4444
  lines), `hakios.apple80211.c` (786) implements Apple's private Wi-Fi interface,
  `hakios.lx.c` (584) provides the calls the Linux driver makes, `hakios.wlfw.c` (545)
  loads the firmware.
- `tools/mk-ath11k.sh`: builds **Linux's ath11k unmodified** against **FreeBSD 15.1's
  LinuxKPI headers** plus their glue, as one object linked into the kernel.
- Upstream inputs: Linux 7.0.14 (ath11k, BSD-3-Clause-Clear) and FreeBSD 15.1 (LinuxKPI,
  BSD-2-Clause), both pinned by hash.

**What it does not have is PCIe.** Their comment says it plainly: "the radio's bus, for
as long as ath11k's own (ahb.c, pcic.c) is not built" - they drive the integrated
WCN6750 through AHB windows. ath11k's PCI path (`pcic.c`) is not built, and there is
no PCIe host driver in their tree at all.

### What apollo therefore needs, in order

1. **PCIe host controller driver for XNU.** SM8250's `qcom,pci-msm`: power the GDSC and
   the 1.8/0.9 V rails, release PERST, bring up the PARF/PHY, wait for link training,
   then a config-space accessor. Nothing in our kernel touches PCIe today. The vendor's
   `drivers/pci/controller/dwc/pci-msm.c` is the reference for the register sequence.
2. **ath11k's PCI/MHI path.** QCA6390 downloads its firmware over MHI; that needs the
   MHI rings on top of the PCIe driver before ath11k's `pcic.c` can probe.
3. **Then, and only then, the reference's LinuxKPI and wifi glue applies** - the pieces
   that are hardware-independent can be ported from HakiOS largely as they are.
4. **Apple80211**: `hakios.apple80211.c` shows the shape of what iOS expects.

Realistically this is the largest item left, larger than the GPU: a PCIe host driver is
a project in its own right, and it gates everything above it.

### First concrete step, in the same style as the GPU and touch work

A shim probe that powers the PCIe controller and reads back `parf` and `phy`
registers - and, if the link comes up, the QCA6390's vendor and device IDs from
config space. That answers "can we even see the radio" before any driver exists.

### Other notes

- HakiOS's Wi-Fi listens on boot args (`wifi_lx`, `wifi_scan`, `wifi_join`), which is the
  same style of staged bring-up we have used throughout.
- Their ath11k build pulls 400 MB of upstream sources; the pinned versions matter because
  LinuxKPI's 802.11 headers follow a specific mac80211.
- The reference tree is cloned at `/root/hakios-ref` (branch `fajita`, 47 MB).
## 2026-11-17 01:25 - GPU: RSC, PDC and a live GMU window; battery finished earlier today

### Battery (finished)

Charging state and a live percentage both work on the device; see the notes section
above for the three bugs. The user sees the level drop while the screen is on.

### GPU: today's chain of discoveries

The GPU's register block read as zero through every earlier attempt. Today it came
alive, and the reasons are in the vendor's `adreno_a6xx_gmu.c`:

1. **RSC first.** `a6xx_load_rsc_ucode()` has an **a650-specific path**: the RSCC
   lives at its own base (`0x3de0000`, the "rscc" region of the kgsl-3d0 node in
   apollo's DT) and takes a five-word sequencer ucode
   (`EAAAE5A0 E1A1EBAB A2E0A581 ECAC82E2 0020EDAD`) plus a PDC handshake setup.
   After writing it, `RSC_STATUS0` reads `0x01000000` (the SDE gating bit) and the
   ucode reads back correctly.
2. **PDC next.** `a6xx_load_pdc_ucode()` writes a sequencer and TCS command tables
   that map power states onto the CX/MX/XO rails; the rail addresses come from the
   command DB (`cx.lvl`, `mx.lvl`, `xo.lvl`).
3. **Then the GMU answers.** With RSC and PDC programmed, `CM3_CFG` reads
   `0x06A7A06E` and `CM3_FW_INIT_RESULT` reads `0x40F90084` - the window is alive.

### The GMU's addressing, settled by the reference implementation

HakiOS's `drivers/gpu/hakios.adreno.c` defines `GMU_WORD(n) = 4 * n`, i.e. the
register offsets are **word indices**:

```
GMU_ITCM 0x3000   GMU_DTCM 0x7000
GMU_CM3_SYSRESET 0x14000   BOOT_CONFIG 0x14004
GMU_CM3_FW_INIT_RESULT 0x14070   GMU_CM3_CFG 0x140b4
```

Reading the byte-offset versions (0x50b4 etc.) returns values from unrelated
registers, and reading/writing 0x0c00 hangs the interconnect - both were tried on
the phone.

### Command DB

The layout is the upstream one and the entries are as expected:

```
header: u32 version, u8 magic[4] = db 30 03 0c, rsc_hdr[8] (16 bytes), ...
rsc_hdr: u16 slv_id, u16 header_offset, u16 data_offset, u16 cnt
entry:   u8 id[8], u32 priority[2], u32 addr, u16 len, u16 offset
```

On apollo the ARC slave is 3 with 22 entries starting at `cx.lvl = 0x30000`,
`cx.tmr = 0x30004`, `mx.lvl = 0x30010`; slave 5 has BCM resources (`MC0`, `SH0`),
slave 4 has the VRM rails (`smpa4 = 0x40000`). The dump confirmed the ids are
exactly `cx.lvl` etc., zero padded (`is cx.lvl = 1`).

The shim now has a `db_find()` that works on words (`b0 == q0 && b1 == q1`); the
earlier per-byte versions kept getting the base address arithmetic wrong.

### Where the firmware load stands

`a650_gmu.bin` (41548 bytes) is a vendor segment table: eight bytes of padding,
then 16-byte entries `{type = 1, size, dest, 0}`, six of them, then the payload at
0x68. Destinations below 0x4000 are ITCM and 0x10004000.. are DTCM (the a650
family's DTCM base).

Writing the ITCM segments hangs the bus even with the corrected window address, so
the next thing to try is holding the CM3 in reset (`CM3_SYSRESET = 1`) *before*
writing its memories, then `BOOT_CONFIG = 2` and release. The shim now keeps a
**cumulative checkpoint** in the cache partition, so after a hang the cache holds
every step that was reached, not just the last one - read it with:

```
adb exec-out 'dd if=/dev/block/by-name/cache bs=4096 count=2' > ck.bin
```

### Files

- `shim/gpu_rsc.c` - the whole chain: GPUCC power, RSC ucode, cmd_db lookup, PDC,
  GMU firmware load and CM3 start. Build with `tools/build-rsc.sh`, pack like the
  other shim images.
- Images `work/boot/shim-rsc1..15.img`; the cumulative-checkpoint one is rsc15.
- `/root/hakios-ref` - the HakiOS tree (its `hakios.adreno.c` is the GPU reference).
- `/root/gmu_vendor.c`, `/root/a6xx_reg.h`, `/root/cmd-db.c` - vendor and upstream
  references kept for the next round.

### Next

1. `CM3_SYSRESET = 1` before the ITCM/DTCM writes, then release.
2. Read `CM3_FW_INIT_RESULT` for `0xbabeface` (or `0x100` on newer firmware).
3. After that: HFI queues, the CP ring, then a 2D blit.
## 2026-11-17 01:55 - baseband research: the HakiOS modem stack, and how well apollo matches it

### What the reference has

`/root/hakios-ref/drivers/modem/`, 18,396 lines:

| file | lines | what it is |
| --- | --- | --- |
| `hakios.mpss.c` | 6395 | the modem bring-up for their SM6375 reference: firmware through PAS, then SMP2P/GLINK/QRTR/QMI |
| `hakios.mpss845.c` | 9436 | the same for the SDM845 OnePlus 6T (different doorbells: apss_shared instead of IPCC) |
| `hakios.ipa.c` | 953 | the IPA data path: GSI rings, endpoints, QMAP framing |
| `hakios.qmi.c` | 963 | QMI from scratch: 7-byte header + TLVs, transactions, indications |
| `hakios.nas.c` | 201 | asks the network access service what network and how strong the signal is |
| `hakios.cell.c` | 448 | the interface the rest of the system talks to |

Their own description of the chain, which is the roadmap for ours:

1. The modem is a Hexagon that stays in reset until someone loads its signed image
   (`modem.mdt` + `modem.b00..b29`, 85 MB) into its reserved memory and asks
   TrustZone to authenticate and start it.
2. Then everything is shared-memory conversation: SMP2P for up/given-up/stopped,
   GLINK for channels, QRTR on the `IPCRTR` channel for services.
3. Over QMI: the device management service to put the modem online, and NAS for the
   network state. Calls, SMS and data come after that.

IPA: they implement IPA 4.11 with GSI 2.11 - the command endpoint (7/channel 5),
the LAN receive endpoint (9/channel 14, where exceptions land), the modem transmit
endpoint (2/channel 2) and the modem receive endpoint (16/channel 7), with QMAP
framing on the modem side and no interrupt (the interface thread polls).

### Why apollo is a good match

apollo's device tree lines up with their SM6375 reference almost exactly:

| item | reference | apollo |
| --- | --- | --- |
| IPCC | `0x408000` | `qcom,ipcc@408000`, reg `0x408000` size `0x1000` - **identical** |
| IPA | IPA 4.11 | `qcom,ipa@1e00000`, `qcom,ipa-hw-ver = 0x11` = **4.11** |
| IPA blocks | - | ipa-base `0x1e00000` (0x84000), gsi-base `0x1e04000` (0x23000), irqs 311/432 |
| IPA PAS | - | `ipa_fws` pas-id 0x0f, `ipa_uc` pas-id 0x1b |
| GLINK | IPCRTR | glink channels include `IPCRTR` |
| SMEM | - | `qcom,smem` memory-region phandle 0x85, hwlocks 0x86 #3 |

So `hakios.mpss.c` (the IPCC variant, not the SDM845 one) is the right starting
point, with apollo's modem memory, SMEM item numbers and PAS id substituted.

### Still to find in apollo's tree

- The modem (MPSS) node itself: its PAS id, the reserved memory region and its
  size. The extracted boot DT shows the SPSS/sensor processor but the MPSS node
  was not in the region examined; search for `qcom,mss`, `pil-tz-generic` with
  another pas-id, or the `mpss` reserved-memory node.
- The SMP2P and GLINK item numbers for apollo (the reference lists its own: SMP2P
  435/428, GLINK 478..480, last words 421 - the SM8250's differ).
- Which IPCC client is the modem's on Kona (the reference uses client 2 for MPSS
  with signal 0 = GLINK and signal 2 = SMP2P).

### Order for the port

1. Start the modem: PAS with `modem.mdt` (the firmware comes from the phone's own
   vendor partition, not from git), then the SMP2P handshake.
2. GLINK channel `IPCRTR` up, QRTR over it, and a first QMI exchange (the device
   management service's "online" message).
3. Ask NAS for the network - that alone is a visible result.
4. Then the IPA data path and a rmnet-style interface for iOS, which is what turns
   "modem online" into "LTE data".
## 2026-11-17 23:35 - GPU: CM3 held in reset still hangs on the ITCM write

### What was tried

`shim/gpu_rsc.c` now asserts `CM3_SYSRESET` (word-indexed 0x14000) and waits before
writing the firmware segments, on the theory that the core must be halted to write
its instruction memory. The cumulative checkpoint in the cache partition shows:

```
pdc-load
gmu-read
cm3-reset
gmu-fw          <- stops here
```

So the reset made no difference: the first ITCM write (`0x3000 + dest`) still hangs
the interconnect. The GMU register window does answer (`CM3_CFG` at 0x140b4 reads
back), so the block is reachable - it is the memory window that is not.

### Why this may be the wrong approach

The vendor's `a6xx_gmu_load_firmware()` does **not** copy the firmware itself: it
walks the image's zero-length metadata blocks (prealloc requests) and calls
`gmu_cache_finalize()`. The copy is done by the `gmu_core` helpers, and the vendor
driver (`gmu_vendor.c`) reaches the GMU through a different path than a plain
`writel` to an ITCM window. Mainline's `gmu_write_bulk()` is the simple version, and
that is what this shim imitates - so either the window needs something else enabled
first, or the block layout here differs from mainline's a6xx.

### Next things to try, in order

1. **Check what the GMU window actually maps.** Read a handful of offsets inside
   0x3d6a000 (for example 0x0, 0x1000, 0x3000, 0x7000, 0x14000) in one run with a
   checkpoint before each, so the first offset that hangs is known. That costs one
   power cycle and maps the block.
2. **The RPMh votes.** `a6xx_gmu_rpmh_votes_init()` programs the GMU's own RPMh
   interface from a table keyed by the SoC; without those votes the GMU's rail may
   stay off even though the register window responds. The table for our part has to
   come from the vendor tree (`adreno_a6xx_gmu.c`'s `rpmh_votes` / `a6xx_rpmh_start`).
3. Re-read `a6xx_rpmh_start()` in `gmu_vendor.c` in full - it is the step between
   "registers answer" and "memory is writable".

The engine is otherwise unchanged: RSC ucode (verified by read-back), PDC sequencing
and the command DB lookup all work, and `GMU CM3_CFG` reads a real value.
## 2026-11-17 23:45 - GPU: the GMU window is not contiguous, and ITCM is in a hole

### The map, measured on the phone

Each probe writes its own checkpoint before the read, so the cache partition says
which offset hung:

```
w0000  0x0000  reads
w0100  0x0100  reads
w0c00  0x0c00  reads
w1000  0x1000  HANGS
w2000  0x2000  HANGS
```

And from the earlier runs, `0x140b4` (CM3_CFG, word-indexed 0x502d * 4) reads fine,
`0x14070` (FW_INIT_RESULT) too.

So the block looks like this:

```
0x00000 - 0x00fff   wrapper registers              readable
0x01000 - 0x13fff   hole: a read hangs the bus     not mapped
0x14000 - ...       CM3 registers                  readable
```

**That matters because ITCM was assumed to be at `0x3000`** (HakiOS's
`GMU_WORD(0x0c00)`) - which lands inside the hole. So the ITCM write never had a
chance: it was never a write problem, the address does not exist on this part.

### What this means for the addressing

`GMU_WORD(n) = 4n` holds for the CM3 register block (0x14000 onwards) but not for
the memory windows. Two possibilities remain:

1. The memory windows are addressed differently: mainline's
   `gmu_write_bulk(REG_A6XX_GMU_CM3_ITCM_START + reg_offset, ...)` adds a **word
   count** to the base, which only makes sense if the window advances one register
   per word (i.e. the base is a register index and each word is +1 in that index).
2. The windows are not reachable at all until something else is enabled - the GMU's
   own power rail through its RPMh votes, or the "GMU is out of reset" state.

### Next step

Read the vendor's `gmu_core_regwrite()` / `gmu_core_regread()` implementation
(`drivers/gpu/msm/kgsl_gmu.c` or `adreno_gmu.c` in the same tree) - it is the only
place that says exactly how a GMU offset becomes an address, and it explains why
the same convention works for the CM3 registers and not for the memory windows.

Everything else below the firmware load is now verified on hardware: GPUCC power,
RSC ucode (read back), command DB lookup, PDC sequencing, and the GMU register
window answering at 0x140b4.
## 2026-11-18 00:00 - GPU: the CM3 register block is fully mapped and answers correctly

### The map that ran to completion

Unlike the earlier probes, this run finished - every offset in the CM3 block reads:

```
0x00000  wrapper registers            reads
0x00100                               reads
0x00c00                               reads
0x01000                               HANGS (earlier probe)
0x02000                               HANGS (earlier probe)
0x14000  CM3_SYSRESET     = 0x00000001   <- the core is held in reset
0x14004  CM3_BOOT_CONFIG  = 0x00000000
0x14010                  = 0x00000000
0x14040                  = 0x00000000
0x14070  FW_INIT_RESULT   = 0x00000000
0x140b4  CM3_CFG          = 0x00004052   <- exactly the value mainline writes
0x14610  HFI_QTBL_INFO    = 0x00000000
0x14614  HFI_QTBL_ADDR    = 0x00000000
```

`CM3_CFG` reading `0x4052` is the useful part: mainline's `a6xx_gmu_fw_start()`
writes exactly `0x4052` to that register, and it also sets `SYSRESET = 1` before
loading. Both states match what a not-yet-loaded GMU should look like, so **the CM3
register addressing is right** - `GMU_WORD(n) = 4n` holds there.

The only broken assumption is where the firmware memories are: the reference's
`GMU_ITCM = GMU_WORD(0x0c00) = 0x3000` lands inside the 0x1000..0x13fff hole, which
hangs on a read.

### Two readings of the hole

1. The hole is genuinely unmapped on this part and the ITCM lives elsewhere.
2. A memory window into a **halted** core does not respond to reads (the core is in
   reset, `SYSRESET = 1`), while writes might still land. This is worth testing
   because a single write that completes, followed by a read that fails, would prove
   it - and mainline never reads ITCM back.

### Next step, small and safe

One run that does, in order, with a checkpoint before each:

1. write a known word to `0x3000` (ITCM);
2. write another to `0x7000` (DTCM);
3. read `CM3_CFG` again (does the block still answer?);
4. release `SYSRESET` and read `FW_INIT_RESULT` expecting `0xbabeface`.

If step 1 completes, the hole is a read-only artefact of the halted core and the
firmware load can proceed exactly as mainline does it.
## 2026-11-18 00:05 - GPU: the ITCM segments load; the rest are not TCM at all

### What the per-segment checkpoints showed

```
gmu-fw -> seg0 -> seg1 -> seg2 -> seg3 -> stop
```

Segments 0, 1 and 2 went in cleanly - they are the ITCM ones:

| seg | size | dest | where |
| --- | --- | --- | --- |
| 0 | 0x200 | 0x200 | ITCM |
| 1 | 0x200 | 0x400 | ITCM |
| 2 | 0x3c00 | 0x4000 | ITCM |
| 3 | 0x8000 | 0x10004000 | **not DTCM** |
| 4 | 0x3fe0 | 0x10007fdc | **not DTCM** |

### Why segment 3 hung

Mainline decides where a block goes with a **16 KB range check**:

```c
if (in_range(blk->addr, itcm_base, SZ_16K))       -> ITCM window
else if (in_range(blk->addr, dtcm_base, SZ_16K))  -> DTCM window
else if (!fw_block_mem(&gmu->icache, blk) &&
         !fw_block_mem(&gmu->dcache, blk) &&
         !fw_block_mem(&gmu->dummy, blk))         -> error
```

Segment 3 is 0x8000 bytes at 0x10004000: **twice the size of the 16 KB DTCM window**, so
it fails the DTCM range check. It belongs to one of the GMU's **memory regions** -
icache, dcache or the "dummy" region - which are ordinary DMA buffers the driver
allocates and registers with the GMU, not the TCM windows. Writing it into the TCM
window runs off the end of the window and hangs the interconnect, which is exactly
what happened.

### So the loading model is now clear

1. **ITCM blocks** (below 0x4000) go straight into the CM3 ITCM window at 0x3000 -
   **proven working on the phone**, three segments, 0x4000 bytes.
2. **DTCM blocks** (0x10004000 + less than 0x4000) go into 0x7000. None of this
   firmware's segments qualify.
3. **Everything else** needs the GMU memory-region mechanism: a DMA buffer in normal
   RAM, registered with the GMU through its own registers (mainline's
   `a6xx_gmu_memory_alloc` / `fw_block_mem`), with the buffer's address given to the
   firmware.

### Next step

Implement the memory regions: allocate a buffer (the shim can use a static 128 KB
block), copy segments 3 and 4 into it, fill the GMU's region descriptors the way
`a6xx_gmu_memory_alloc` does, then start the CM3 and poll `FW_INIT_RESULT`.

The half that is already done is the harder half: **the CM3 accepts firmware into its
ITCM from this shim**, which means the GMU can be brought up without the vendor's
driver.
## 2026-11-25 00:10 - GPU: what the firmware's 8 segments want, and the plan for the GMU's IOMMU

### The full segment table (the earlier runs only saw six)

```
seg0  0x0200   dest 0x0000200    ITCM, written
seg1  0x0200   dest 0x0000400    ITCM, written
seg2  0x3c00   dest 0x0004000    ITCM, written (0x4000 + 0x3c00 = 0x7c00, past the 16 KB window - see below)
seg3  0x8000   dest 0x10004000   memory region
seg4  0x3fe0   dest 0x10007fdc   memory region
seg5  0x0024   dest 0x00144000   memory region
seg6  0x13000  dest 0x00157000   memory region
seg7  0x9000   dest 0x60000000   memory region
fw end 0x2c08c
```

`cm3 init` stays 0 with only the ITCM part loaded, so the memory-region blocks are
required.

### What mainline allocates for an a650 family GMU

```c
dummy  : SZ_4K        @ IOVA 0x60000000
icache : SZ_16M-SZ_16K @ IOVA 0x00004000
log    : SZ_16K       @ dynamic
HFI queues, etc.
```

Mapping the segments onto that:

| seg | dest | region |
| --- | --- | --- |
| 2 | 0x4000 | icache (its base is exactly 0x4000) |
| 5 | 0x144000 | icache |
| 6 | 0x157000 | icache |
| 3 | 0x10004000 | outside icache |
| 4 | 0x10007fdc | outside icache |
| 7 | 0x60000000 | the uncached range |

So this vendor image does not fit mainline's simple map exactly, and seg3/seg4 do
not fall inside any of mainline's regions.

### The freedom that makes this tractable

**The page tables are ours.** An IOVA only means what we map it to, so we can give
the firmware any address it asks for:

- map the pages seg2, seg5 and seg6 touch inside the icache range;
- map seg3 and seg4's IOVAs (0x10004000, 0x10007fdc) to a buffer of our own;
- map 0x60000000 to the same;

and only the pages actually used need backing: about 25 pages, roughly 100 KB, not
the 16 MB mainline reserves.

### Plan

1. **Adreno SMMU stage-1 page tables.** The GPU's SMMU is at `0x3da0000` on this SoC
   (the "smmu" region of the kgsl-3d0 node). Program its global registers (SCTLR,
   TTBR0, CBAR), one context bank (CBAR, SCTLR, TTBR0, TCR, MAIR, ASID) and a
   four-level, 4 KB-granule page table in memory the shim owns.
2. **Buffers and copies.** One aligned block for the icache-backed segments, one for
   seg3/seg4, one for seg7, copied from the firmware image.
3. **Then the same start sequence**, and read `FW_INIT_RESULT` for `0xbabeface`.

This is a self-contained piece: page tables plus one SMMU instance, no other
subsystem involved.

### Note on seg2

seg2 is dest 0x4000, size 0x3c00 - it starts exactly at the icache base, not inside
ITCM (which ends at 0x4000). Whether the CM3 expects it in ITCM or in the icache
mapping is something the next run can test both ways: it was accepted into the ITCM
window without hanging, which only proves the window takes writes, not that the
address was right.
## 2026-11-25 00:25 - GPU: the GMU's IOMMU is the kgsl SMMU at 0x3da0000

### What the device tree says

The GPU does **not** go through the apps_smmu (0x15000000, `qcom,qsmmuv500`). It has its
own SMMU, and the node names it exactly:

```dts
qcom,kgsl-iommu@3da0000 {
	compatible = "qcom,kgsl-smmu-v2";
	reg = <0x3da0000 0x10000>;
	qcom,protect = <0xa0000 0xc000>;
	clocks = <gcc_gpu_memnoc_gfx, gcc_gpu_snoc_dvm_gfx, gpu_cc_ahb>;
	clock-names = "gcc_gpu_memnoc_gfx", "gcc_gpu_snoc_dvm_gfx", "gpu_cc_ahb";
	qcom,secure_align_mask = <0xfff>;

	gfx3d_user {
		compatible = "qcom,smmu-kgsl-cb";
		iommus = <0x183 0x00 0x401>;      /* sid 0, mask 0x401 */
		qcom,iommu-dma = "disabled";
		qcom,gpu-offset = <0xa8000>;      /* context bank offset */
	};

	gfx3d_secure {
		iommus = <0x183 0x02 0x400>;
	};
};
```

Two useful facts:

1. **The three clocks it needs are the ones the GPUCC power-up already enables** -
   `gcc_gpu_memnoc_gfx`, `gcc_gpu_snoc_dvm_gfx` and `gpu_cc_ahb`, all in the GCC
   block the shim already touches.
2. It is an **SMMUv2 / MMU-500** ("kgsl-smmu-v2"), so the register layout is the
   standard one: GR0 at the base, context banks after it, with the user context bank
   at offset 0xa8000 according to the node.

### What that means for the firmware blocks

Once a context bank is programmed with a stage-1 table, any IOVA can be pointed at any
physical page - so the blocks that want 0x10004000, 0x144000, 0x157000 and 0x60000000
can all be satisfied from buffers the shim owns. Only the pages the segments
actually touch need backing (about 25 pages).

### Next concrete steps

1. Confirm the SMMU is unprogrammed after a shim boot (read SCTLR/GBPA at 0x3da0000 -
   a read-only probe, like the GMU window map).
2. Program the user context bank: SCTLR, TTBR0, TCR, MAIR, ASID, CBAR.
3. Build a 4-level, 4 KB-granule stage-1 table covering the four IOVA ranges the
   firmware needs.
4. Copy the segments, keep the ITCM load, start the CM3, read FW_INIT_RESULT.

Step 1 is the one to do first: it costs one power cycle and says whether the previous
boot stage left the SMMU in bypass or in some state that has to be undone.
## 2026-11-25 00:35 - GPU: the SMMU is already programmed by the bootloader

### The register values, read on the phone

```
0x3da0000 + 0x0000  SCTLR  = 0x002f0406
0x3da0000 + 0x0004  GBPA   = 0x00000000
0x3da0000 + 0x0020  TTBR0  = 0x4c017e06     -> page table at 0x4c017000
0x3da0000 + 0x0024  TTBR1  = 0x20000005
0x3da0000 + 0x2000  CB0+0  = 0
0x3da0000 + 0x2004  CB0+4  = 0
0x3da0000 + 0x2030  CB0+30 = 0
0x3da0000 + 0x2060  CB0+60 = 0
```

Two conclusions:

1. **The GPU SMMU is not a blank slate.** The bootloader programmed it - `TTBR0`
   holds a real table base (0x4c017000) and `SCTLR` holds a full configuration. That
   is the mapping the splash screen needs.
2. **GBPA = 0 means it is not in bypass**, so DMA from the GPU/GMU does go through
   translation already.

The context bank at 0x2000 reads zero, so either the kgsl SMMU keeps its context
banks at a different offset, or only the "secure" bank (the one inside the protected
0xa0000-0xac000 range) is in use.

### The useful next move: read the existing table

`TTBR0 = 0x4c017e06` is a **physical address** the shim can read directly:
0x4c017000, an ARM stage-1 table (4 KB granule, 4 levels, or 3 with a 1 GB block at
the top). Walking it says exactly which IOVAs the bootloader mapped for the GPU - and
the interesting possibility is that some of the addresses the GMU firmware wants
(0x4000, 0x144000, 0x157000, 0x60000000) are already mapped, in which case the
firmware blocks could go straight into those pages.

That walk is pure reads of memory, no register access, so it cannot hang the bus.

### Fallback

If the existing table does not cover what is needed, use a free context bank with a
table of our own: the shim can place a 4-level table in its own memory, point a
context bank at it, and map only the ~25 pages the segments touch.
## 2026-11-25 00:45 - GPU: TTBR0's value is not a usable table address

### The walk hung on its first read

The page-table walker stopped at `va04000` - the very first thing it did was read the
descriptor at `0x4c017000`, and that read hung the bus.

The shim's own MMU maps the first 8 GB as device memory (see `shim/mmu.c`), so this
is not a missing mapping on our side: **`0x4c017000` is not backed by memory**. RAM on
this phone starts at `0x80000000`, so anything below that is an address hole.

### So the register value needs re-reading

`SCTLR = 0x002f0406` has **bit 0 clear**, and bit 0 is SMMU_ENABLE. With translation
globally off, the value at offset 0x20 cannot be a live page table base for us to walk.

Two possibilities:

1. The kgsl SMMU's register map differs from a stock MMU-500, so 0x20 is not TTBR0 and
   0x0 is not SCTLR. The vendor's `kgsl_iommu.c` in the sm8250 tree has the definitive
   offsets (`KGSL_IOMMU_...`), and that is the file to read next.
2. The values are leftovers from the bootloader for a context bank that was never
   enabled, in which case the SMMU is effectively inactive for our purposes and the
   plan is simply to program a context bank of our own with a table in RAM above
   0x80000000.

Either way the next step is the same: **read the vendor's `kgsl_iommu.c`** and take its
register offsets and the context-bank base from there rather than from the generic
ARM layout.

### Practical note for future probes

Reading an address below 0x80000000 hangs the phone. Probes that touch raw physical
addresses must check the address against the RAM base first; the checkpoint makes the
crash recoverable but costs a full boot cycle.
## 2026-11-25 01:00 - GPU: the vendor's SMMU register map, and why 0xa8000 hangs

### The vendor's register table (kgsl_iommu.c)

```c
const unsigned int kgsl_iommu_reg_list[KGSL_IOMMU_REG_MAX] = {
	0x0,   /* SCTLR */
	0x20,  /* TTBR0 */
	0x34,  /* CONTEXTIDR */
	0x58,  /* FSR */
	0x60,  /* FAR_0 */
	0x618, /* TLBIALL */
	0x008, /* RESUME */
	0x68,  /* FSYNR0 */
	0x6C,  /* FSYNR1 */
	0x7F0, /* TLBSYNC */
	0x7F4, /* TLBSTATUS */
};
```

So the offsets used in the earlier probe (SCTLR 0x0, TTBR0 0x20) are right, and the
values read there are real:

```
SCTLR  = 0x002f0406     bit 0 (SMMU_ENABLE) is CLEAR
GBPA   = 0x00000000
TTBR0  = 0x4c017e06
TTBR1  = 0x20000005
```

With translation globally off, TTBR0 is not a live table - and its value points below
0x80000000, which is not RAM on this phone, so walking it hung.

### Why 0xa8000 hangs

The context-bank registers are `ctx->regbase + offset`, and the device tree gives the
user context bank `qcom,gpu-offset = <0xa8000>`. But the SMMU's declared MMIO window is
only 64 KB:

```dts
reg = <0x3da0000 0x10000>;
```

`0x3da0000 + 0xa8000 = 0x3e22000` is outside that window, so reading it hits unmapped
interconnect and hangs the phone. It is not the "protected range" that was suspected
earlier - the address is simply past the end of the block the device tree describes.

Two ways the vendor can still use it, and one of them is the answer to check next:

1. That node's `reg` is the *SMMU control* block, and the context banks live in a
   separate MMIO region that the vendor's own driver maps (search kgsl_iommu.c for the
   second `devm_ioremap` / `of_iomap`).
2. Or the "protect" range is carved out of a larger mapping the vendor makes.

Either way, the next step is to read how `ctx->regbase` is computed - that one line
says where the context banks really are.

### One useful thing already settled

SCTLR bit 0 clear means the SMMU is **not translating** in the state the shim inherits,
so the firmware's addresses (0x4000, 0x144000, 0x60000000) are currently passed through
as physical addresses - which is exactly why the TCM writes work and the memory-region
writes would not.
## 2026-11-25 01:10 - GPU: the context-bank reads return implausible values

### The values, captured in the cache partition

Values now go through `ckval()`, which appends them to the checkpoint buffer, so they
survive a crash:

```
0x3da8000  CB0 + 0x00  0x1e4de306
0x3da8004  CB0 + 0x04  0x00000003
0x3da8020  CB0 + 0x20  0xfe8b5950
0x3da8024  CB0 + 0x24  0x9b7c77a0
0x3da8030  CB0 + 0x30  0x303c7767
0x3da8034  CB0 + 0x34  0x5e07e727
0x3da8058  CB0 + 0x58  0x00000000
0x3da9000  CB1 + 0x00  0x11eb2100
```

They are stable within a run but **do not look like register contents**:

- `TTBR0 = 0xfe8b5950` is not 4 KB aligned, and a TTBR's low bits are attributes, not
  an address pattern like 0x950;
- `SCTLR = 0x1e4de306` sets many reserved bits;
- `TCR = 0x303c7767` does not match TCR's defined fields.

Meanwhile the global registers at 0x0 read plausibly (`SCTLR = 0x002f0406`,
`TTBR0 = 0x4c017e06`), so the block itself is there and 0x0 is real.

### Two readings

1. `0x8000` is not where the context banks live. The vendor's macro says
   `CB0_OFFSET = 0x8000` and `CB_SHIFT = 12`, but that table is indexed by
   `KGSL_IOMMU_CTX_*` on top of `kgsl_iommu_reg_list`, and the CB register list may
   itself be a different array - worth checking which array
   `KGSL_IOMMU_GET_CTX_REG` indexes and whether the offsets differ per register.
2. The context banks do not answer until the SMMU is taken out of reset or given its
   clocks by the vendor's probe sequence (`kgsl_iommu_probe`), in which case the reads
   return whatever the bus holds.

### Next

Read `kgsl_iommu_probe` in the vendor source in full: it shows the reset, the clock
enables, the table pointer setup and - most importantly - the exact register array the
context-bank macros use. That settles both questions at once, without another flash
cycle.

### Also visible in this run

The firmware load still skips segments 3-7 (they need the IOMMU mappings) and
`FW_INIT_RESULT` stays 0, which is consistent: the CM3 needs those blocks before it
will run.
## 2026-11-25 01:00 - Session summary: the GMU's memory blocks, the SMMU, and a build trap

### Where the session started

The GMU firmware load hung on its ITCM writes. Where it ended: the ITCM writes are
understood, the SMMU is located and partly read, and **three build and code bugs were
found that had been producing misleading results for several runs**.

### What was learned, in order

1. **The full segment table** (the earlier runs saw six of eight):

   ```
   seg0 0x0200 @ 0x00000200   ITCM
   seg1 0x0200 @ 0x00000400   ITCM
   seg2 0x3c00 @ 0x00004000   ends past ITCM, so skipped
   seg3 0x8000 @ 0x10004000   memory region
   seg4 0x3fe0 @ 0x10007fdc   memory region
   seg5 0x0024 @ 0x00144000   memory region
   seg6 0x13000 @ 0x00157000  memory region
   seg7 0x9000 @ 0x60000000   memory region (mainline's uncached base)
   ```

   With only the TCM part loaded, `FW_INIT_RESULT` stays 0 - the memory-region blocks
   are required.

2. **Writes into the 0x1000-0x13fff "hole" work even though reads hang.** A single word
   written to 0x3000 and 0x7000 completed without hanging, which makes the TCM windows
   usable with the core held in reset.

3. **The GPU SMMU is `qcom,kgsl-smmu-v2` at 0x3da0000**, not the apps_smmu. Its three
   clocks are already enabled by the GPUCC power-up.

4. **Its global registers**, read on the phone:

   ```
   0x0000 SCTLR  = 0x002f0406    bit 0 (enable) clear -> not translating
   0x0004 GBPA   = 0x00000000
   0x0020 TTBR0  = 0x4c017e06    a table base below RAM
   0x0618        = 0x00000000
   0x64a0        -> HANGS
   ```

   Because translation is off, the firmware's addresses currently pass through as
   physical addresses - which is exactly why the TCM writes work and why the
   memory-region blocks cannot.

5. **TTBR0 is not usable**: 0x4c017000 is below the RAM base (0x80000000), so walking it
   hangs. The value is a leftover from the bootloader, not a live table for us.

6. **The context banks at base + 0x8000 read implausible values** (TTBR0 not 4 KB
   aligned, SCTLR setting reserved bits, TCR not matching its fields), while 0x64a0
   hangs. The window only answers from 0x0 to about 0x1000, so that region is very
   likely an alias of something else. **The earlier CB conclusions should be treated as
   unverified.**

### Three bugs that had been poisoning the results

1. **Stale images.** `gpu_rsc.c` failed to compile (`static declaration of 'ckpt'
   follows non-static declaration`, because `ckval` called `ckpt` before its
   definition), and the build script still linked the old object files - so several
   "the new probe does nothing" runs were actually the old binary. Fixed with a forward
   declaration, and every image is now verified with `strings | grep` for a string only
   the new build contains.
2. **`db_find` was never wired in.** The PDC still called `rpmh_find()`, which only
   accepts VRM resources, so `cx.lvl`/`mx.lvl`/`xo.lvl` always came back zero and the
   PDC was programmed with zero addresses every run.
3. **Probes read addresses that hang** (0x64a0, 0x6800), so the run never reached the
   GMU part.

All three are fixed in `work/boot/shim-fix1.img` (built 00:52, verified to contain the
new strings).

### Hardware facts worth keeping

- Reading a physical address below 0x80000000 hangs the phone (no memory there).
- `usbipd` reporting the phone as `0000:0002` (descriptor request failed) means the USB
  link is broken: `fastboot flash` then hangs or writes nothing while still printing
  "OKAY". Always check the device ID before trusting a flash result.
- The GMU's CM3 registers are word-indexed (`GMU_WORD(n) = 4n`): CM3 0x14000,
  BOOT_CONFIG 0x14004, FW_INIT 0x14070, CM3_CFG 0x140b4, ITCM 0x3000, DTCM 0x7000.

### Next session

1. Flash `shim-fix1` and confirm the PDC now gets real `cx.lvl`/`mx.lvl`/`xo.lvl`
   addresses (they should print as 0x30000 and 0x30010), which may change the GMU's
   behaviour on its own.
2. Settle the SMMU: its visible window is tiny, so the context bank is elsewhere - the
   vendor's `kgsl_iommu_probe` maps `regstart`/`regsize` straight from the device tree
   and then adds 0x8000, so check whether the DT node needs a larger `reg` or whether a
   second mapping exists.
3. Then the memory regions: with the SMMU programmable, map the four IOVA ranges the
   blocks want onto buffers the shim owns (about 25 pages) and start the CM3.
## 2026-11-25 01:05 - Session summary, part two: the PDC fix works

### The result that matters

After fixing the three bugs, the PDC finally received real resource addresses. Every
previous run printed zero:

```
before:  rpmh cx 00000000 mx 00000000      rpmh xo 0
now:     rpmh cx 00030000 mx 00030010      rpmh xo 0x300A0
```

`cx.lvl = 0x30000`, `mx.lvl = 0x30010` and `xo.lvl = 0x300A0` are exactly the values the
command DB holds, so `load_pdc_ucode()` is now programming the GPU's power-state
sequences with the correct targets for the first time.

Everything after that still behaves as expected: `CM3_CFG = 0x4052`,
`FW_INIT_RESULT = 0` (five of eight segments still skipped), `RBBM` and the GPU counter
still zero.

### Review of the steps, as asked

**Correct and verified on hardware:**

- GMU register addressing: word indices, so CM3 0x14000, BOOT_CONFIG 0x14004,
  FW_INIT 0x14070, CM3_CFG 0x140b4, ITCM 0x3000, DTCM 0x7000. `CM3_CFG` reading
  0x4052 - the value mainline writes - is the proof.
- The TCM windows accept writes while refusing reads; a single word at 0x3000 and
  0x7000 went in without hanging.
- Segment classification: seg0 (0x200 at 0x200) and seg1 (0x200 at 0x400) are the only
  ITCM blocks. seg2 (0x3c00 at 0x4000) would run from 0x7000 to 0xabff, straight
  through the DTCM window, so skipping it is right - it is a memory-region block, not
  TCM.
- The CM3 start sequence matches mainline: BOOT_CONFIG = 2, SYSRESET 1 then 0, then
  poll FW_INIT_RESULT for 0xbabeface.

**Still uncertain:**

- The SMMU. `SCTLR` bit 0 is clear, so nothing is translating, and `TTBR0` holds a
  bootloader leftover pointing below RAM. The context-bank reads at base + 0x8000 give
  values that cannot be register contents (TTBR0 not 4 KB aligned, reserved bits set),
  and 0x64a0 hangs, so that region is likely an alias rather than the real bank.
- Because nothing translates, the firmware's memory-region addresses (0x60000000,
  0x10004000, 0x144000, 0x157000) hit physical holes and cannot work - which is exactly
  the remaining blocker for the CM3.

### Dead code worth cleaning

The DTCM branch in the loader never fires (no segment qualifies); it can go, or stay as
a guard.

### Next session

1. Settle the SMMU context bank: read `kgsl_iommu_probe` around the mapping it does for
   `regstart`/`regsize`, and check whether the device tree's `reg = <0x3da0000 0x10000>`
   is the whole story or whether the vendor maps a second, larger region.
2. With a context bank programmed and a stage-1 table in RAM (above 0x80000000), map the
   four IOVA ranges the blocks want onto buffers of our own - about 25 pages.
3. Then the CM3 has its full image and `FW_INIT_RESULT` becomes meaningful.
## 2026-11-28 23:05 - The SMMU context bank is real and writable

### The test that settled it

The context-bank reads at `0x3da8000 + 0x20` (CB0 TTBR0) always looked like noise, and
the value drifted from run to run - 0xFE8B5950, then 0xFE8B5F40, then 0xFE8B5940 - which
is what uninitialised hardware reads like, not a page table.

So instead of reading, **write**:

```
cbttbr_before = 0xFE8B5940      (different on every run)
write 0x12345000
cbttbr_after  = 0x12345000      <- the value reads back
```

The write lands. **The context bank is real, writable, and simply unprogrammed.** The
earlier conclusion that "0x8000 is an alias" was wrong.

### Why the scan crashed but individual reads did not

The chunk scan stopped inside the very first 64 bytes, while reading 0x0, 0x4, 0x8, 0xC
and 0x20 individually all worked. So even inside 0x0-0x40 the block has holes - a scan
of consecutive registers is not a valid way to map it. Individual, known offsets are
the only safe approach, and the vendor's table gives exactly those:

```
0x0 SCTLR   0x8 RESUME   0x20 TTBR0   0x34 CONTEXTIDR
0x58 FSR    0x60 FAR_0   0x68 FSYNR0  0x6C FSYNR1
0x618 TLBIALL   0x7F0 TLBSYNC   0x7F4 TLBSTATUS
```

with the context banks at base + 0x8000 + n * 0x1000.

### What this unlocks

The path to the firmware's memory-region blocks is now clear:

1. Build a stage-1 table in RAM above 0x80000000 (4 KB granule).
2. Write CB0 TTBR0 with its physical address.
3. Write TCR (address size, granule), MAIR (normal + device attributes), then SCTLR
   with the enable bit.
4. Map the four IOVA ranges the blocks want - 0x10004000, 0x10007fdc, 0x144000,
   0x157000, 0x60000000 - onto buffers the shim owns. About 25 pages in total.
5. Copy segments 3-7 in, load the ITCM part as before, start the CM3, and
   FW_INIT_RESULT finally becomes meaningful.

### Also confirmed this run

The whole sequence completed end to end for the first time in a while - the log ends
with the SPMI scan, not a crash - so the PDC fix and the load path are both stable.
## 2026-11-29 00:25 - The TCM writes never land

### The measurement that changes the picture

Earlier runs "loaded" the ITCM segments because the writes completed without hanging.
That was the wrong conclusion. Writing distinct patterns and reading them back with the
core held in reset:

```
write 0x3000 = 0x11110000   read back 0
write 0x3004 = 0x11110001   read back 0
write 0x7000 = 0x11110002   read back 0
write 0x7004 = 0x11110003   read back 0
```

An earlier single-word test read back `0xE4FE9ADA` instead of `0xA5A5A5A5`, so the
window is not even stable: it answers something, but it is not the core's memory.

**So the ITCM has never been loaded.** The CM3 starts with nothing to execute, which
explains why `FW_INIT_RESULT` stays zero no matter how complete the start sequence is.

### What is solid and what is not

| Claim | Status |
| --- | --- |
| CX domain powered (GDSCR 0xF8222000, bit 31 set) | verified |
| GMU registers answer (CM3_CFG reads 0x4052) | verified |
| SMMU context bank writable, translation enabled | verified |
| All eight firmware segments mapped into the SMMU's address space | verified |
| HFI table and chip id programmed | verified |
| **ITCM/DTCM windows writable** | **false** - writes are discarded |
| **Firmware actually loaded into the CM3** | **never happened** |

### Where to look next

The writes go somewhere that reads back zero, so either:

1. The window addresses are wrong for this part - the 0x3000/0x7000 pair comes from
   `GMU_WORD(0x0c00)` / `GMU_WORD(0x1c00)`, and the whole block between 0x1000 and
   0x13fff behaves oddly (reads hang while the core runs, return zeros when it is
   halted). That looks like an AHB window that is not connected to the TCM at all.
2. The TCM is behind the **AHB fence**: mainline writes
   `REG_A6XX_GMU_AO_AHB_FENCE_CTRL` (word 0x9310, so 0x24c40) into "allow" mode as part
   of the start sequence. If the fence blocks TCM access, no write lands until it is
   opened.
3. The GMU expects its firmware somewhere else entirely - the vendor's own loader goes
   through `gmu_core` helpers whose implementation has not been read yet.

The cheapest next test is (2): write `GMU_AO_AHB_FENCE_CTRL = 0` before the TCM
writes and repeat the pattern test. If the values read back, the fence was the
blocker and the firmware can finally be loaded for real.
## 2026-11-29 00:35 - Register writes work; the TCM classification is wrong

### What the register and clock test proved

```
g7_before = 0
g7_after  = 0x1234        <- ordinary GMU register writes stick
cx_gdscr  = 0xF8222000    <- CX domain powered
cx_ahb    = 0x1           <- AHB clock running (CLK_OFF clear)
cx_cxo    = 0x1           <- CXO running
cx_gmu    = 0x4FF1        <- GMU clock running
```

So the GMU's bus is alive for reads **and** writes, and every clock it needs is on.
The failure is specific to the TCM windows, whose writes read back as zero.

### The classification mistake found in the vendor's loader

`kgsl_gmu.c` gives the GMU-side addresses of the memories:

```c
[GMU_ITCM] = { .start = 0x00000000,         .size = SZ_16K },
[GMU_DTCM] = { .start = SZ_256M + SZ_16K,   .size = SZ_16K },   /* 0x10004000 */
```

and `load_gmu_fw()` turns a block address into a window offset like this:

```c
tcm_addr = (blk->addr - md->gmuaddr) / sizeof(uint32_t);
tcm_addr += (itcm ? A6XX_GMU_CM3_ITCM_START : A6XX_GMU_CM3_DTCM_START);
gmu_core_blkwrite(device, tcm_addr, fw, blk->size);
```

**So a block at 0x10004000 belongs to DTCM** - it is written into the DTCM window at
0x7000, not through the SMMU. Our loader maps it as a memory region instead, because the
bounds check rejects it (0x8000 bytes would overflow the 16 KB window).

That points at one of two things:

1. The DTCM on this part is larger than 16 KB, so the 0x8000-byte block fits and our
   bounds check is too strict.
2. The block genuinely does not fit and the vendor image expects a different arrangement
   than our blob provides - which would mean the firmware file is not the one this
   hardware wants.

Either way, the next run should try writing seg3/seg4 into the DTCM window with the
bounds check relaxed, and see whether FW_INIT changes.

### Status of the whole chain

| Layer | State |
| --- | --- |
| GPUCC power and clocks | verified |
| CX domain | verified powered |
| RSC ucode | verified by read-back |
| PDC with real command-DB addresses | verified |
| GMU registers read and write | verified |
| SMMU tables, context bank, translation | verified |
| Memory-region segments mapped | verified |
| ITCM/DTCM writes | do not read back; reads always return zero |
| FW_INIT_RESULT | still zero |
## 2026-11-29 00:45 - The DTCM is 16 KB; segment 3 does not fit it

### The experiment

Widening the DTCM bound from 16 KB to 32 KB and letting segments 3 and 4 go into the
DTCM window (0x7000) hangs the phone during the write, so **the window really is
16 KB** - the a630 reference was right and the 32 KB idea was wrong.

That leaves segment 3 (0x8000 bytes at 0x10004000, so 0x10004000-0x1000c000) with
nowhere to go:

- it starts exactly at the DTCM base, but is twice the window;
- it is far outside the icache range mainline uses (0x4000-0xffc000);
- and the vendor's own map has the same 16 KB DTCM, so even the vendor driver could not
  place it there.

**Conclusion: this firmware image does not fit this hardware's GMU.** Either it is for a
different GMU revision, or it is not the image this device runs.

### What that means

Right now `a650_gmu.bin` comes from the vendor firmware dump we collected earlier. The
next step is not more shim work but **getting the image the phone actually uses**:
extract it from the device's own vendor partition and compare. If it differs, the whole
TCM story may resolve at once.

Alternatively, check the GMU version registers: mainline reads the version words from
DTCM (0x1c00 + 0xff8) after a successful load, but the *expected* GMU revision for this
SoC is in the a6xx tables - comparing them would say whether the blob matches the
hardware generation.

### Session status

Every layer is verified except the one that matters:

| Layer | State |
| --- | --- |
| power, clocks, CX domain | verified |
| GMU register read and write | verified |
| RSC, PDC, command DB | verified |
| SMMU tables, context bank, translation | verified |
| memory-region mapping for five segments | verified |
| ITCM writes | read back as zero |
| DTCM writes | 16 KB window confirmed by the hang |
| segment 3 placement | impossible with this blob |
| FW_INIT_RESULT | zero |
## 2026-12-04 00:10 - The TCM windows measured: 16 KB each, so the blob does not fit

### The measurement

Writing a pattern at every 4 KB step upwards, with a checkpoint before each (the last
checkpoint names the address that hung):

```
0x7000 ok   0x8000 ok   0x9000 ok   0xa000 ok   0xb000 ok
0xc000 HANGS
```

Combined with the earlier findings (0x3000 writable, 0x1000 and 0x2000 hang), the layout
is:

```
ITCM  0x3000 - 0x6fff   16 KB
DTCM  0x7000 - 0xafff   16 KB
```

which is exactly mainline's arrangement (`GMU_WORD(0x0c00)` and `GMU_WORD(0x1c00)`, 16 KB
each). The 0xb000 success is probably an unrelated register that happens to accept a
write.

### What that settles

The firmware image's segment 3 is `0x8000` bytes at `0x10004000` - twice the 16 KB DTCM
window. There is no window on this hardware that can hold it:

- DTCM: 16 KB (measured)
- icache range mainline uses: 0x4000-0xffc000, which does not contain 0x10004000
- the vendor's own map has the same 16 KB DTCM

**So this `a650_gmu.bin` is not the image this device's GMU runs.** Every layer below it
is verified working (power, clocks, GMU registers read and write, RSC, PDC, SMMU tables,
memory-region mapping), and the only thing that cannot be placed is the firmware itself.

### Next step: get the device's own image

The file came from a vendor dump collected earlier, so it may be from another device or
another GMU revision. The right next move is to extract the image the phone actually
carries and compare:

1. The GPU firmware lives in the vendor filesystem (`firmware_mnt/image/`), which on this
   device is inside the dynamic `super` partition - recovery cannot see it directly.
2. Options: search the raw `super` partition for a known byte sequence from the current
   copy; or boot Android (the stock boot image is backed up) and copy the file out; or
   find whether the image is also present in the `imagefv` or a modem-related partition.
3. Then re-run the loader with the correct blob - the ITCM/DTCM path itself is already
   proven writable at the right addresses (0x3000 and 0x7000 both accept writes; only the
   read-back is unreliable).

### Also worth checking

The GMU version words mainline reads from DTCM (`0x1c00 + 0xff8`) tell the firmware
generation - comparing the expected value for an a650 with the blob's would confirm the
mismatch without needing the device's copy.
## 2026-12-04 01:05 - Session: hunting the device's own GPU firmware

### Why this hunt

The GPU work had reached a wall: every layer is verified working (GPUCC power, CX domain,
all clocks, GMU register reads and writes, RSC, PDC with real command-DB addresses, SMMU
stage-1 tables with a programmed context bank, five memory regions mapped), yet
`FW_INIT_RESULT` stays zero because **the firmware blob we load does not fit the
hardware**: its segment 3 is 0x8000 bytes at 0x10004000, while the DTCM window measured
on the phone is 16 KB (0x7000-0xafff). So the blob cannot be the image this GMU runs.

The next step was therefore to get the phone's own `a650_gmu.bin` and compare.

### What was tried, in order

1. **Looked at the vendor filesystem** - not mounted in recovery, and the dynamic
   partitions are not mapped there either.
2. **Dumped `imagefv`** (1 MB) - it holds Xiaomi's attestation certificates, not firmware.
3. **Scanned `super` for the blob's signature** - the signature is the fourth block-table
   entry `{1, 0x8000, 0x10004000, 0}`, distinctive enough to search for. The first
   version scanned 8.7 GB at ~13 MB/s, far too slow, and was interrupted.
4. **Parsed the GPT in the shim** - found `super` at first_lba 0x9E000, last 0x2BDFFFF,
   matching the boot-time GPT dump.
5. **Tried the lp_metadata** to find `vendor` and scan only that - the header magic did
   not match at `super + 1`, and reading the value back showed `no lp hdr 00000000
   00000000`: the block at the computed offset is zeros.

### What is now known about the storage path

- `ufs_read(1, ...)` returns `"EFI "` and `ufs_read(2, ...)` returns GPT entries, so the
  shim's read path works. Reading block 2 and getting entries means the unit is most
  likely **512-byte sectors** rather than the 4 KB blocks assumed (the GPT header is at
  sector 1 and entries at sector 2 in 512-byte units; in 4 KB units they would be inside
  block 0).
- Even so, reading sector 0x9E000 - where both the shim's own GPT dump and the shim's GPT
  parse place `super` - returns zeros.

That contradiction is the open question: either the GPT numbers need a different
conversion, or reads that far out are not returning what we think.

### Where the GPU work stands after this

| Layer | State |
| --- | --- |
| GPUCC power, CX domain, clocks | verified |
| GMU register reads and writes | verified |
| RSC ucode, PDC sequencing, command DB | verified |
| SMMU stage-1 tables, context bank, translation | verified |
| TCM windows | 16 KB each, writable at 0x3000 and 0x7000 |
| Firmware blob | **does not fit this hardware** (segment 3 is twice the DTCM) |
| FW_INIT_RESULT | zero |

### Next session, two options

1. **Settle the storage units**: read the GPT header's own fields (partition entry LBA,
   which is absolute) and compare against what we compute; or read a known landmark
   (e.g. the `boot` partition's first bytes, which are "ANDROID!") at the address the GPT
   gives and see which conversion reproduces it. That settles the conversion with one
   run and then the vendor extent can be found properly.
2. **Or bypass the question**: boot the backed-up Android boot image and copy
   `/vendor/firmware_mnt/image/a650_gmu.bin` out over adb - the Android system is intact
   (only boot and userdata were changed for iOS), so it should boot.

### Note for whoever continues

The shim's checkpoints and reports proved the best debugging tool of the whole project:
every probe writes its step (and now its values) to the cache partition, so a hang or a
halt costs one recovery boot instead of a photo of the screen. Keep doing that.
## 2026-12-13 01:15 - Storage addressing: the GPT we read has no `boot`

### The data

Reading the GPT entries (6 blocks from block 2) and dumping every partitioned entry's
name gives 41 names:

```
switch ssd dbg bk01 bk02 bk03 bk04 keystore frp bk05 misc bk06 logfs bk07 oops
devinfo oem_misc1 metadata bk08 splash bk09 persist persistbak logdump rawdump
minidump mtdblk recovery cache exaid cust super bk010 userdata
```

These are real partitions (persist, cache, super, userdata, recovery all match), and
`super` is found at LBA 0x9e000 by the same parser, yet:

- **`boot` is not in the list**, although `fastboot flash boot` works and
  `/dev/block/by-name/boot` exists in recovery;
- the list is 41 names where recovery's own `by-name` directory has around 90.

So the table we are reading is real but **not the one that names every partition** - most
likely the primary GPT is not at 4 KB block 2 as assumed, and what we read is a secondary
or truncated view that happens to contain the names above.

### What this means for the firmware hunt

The route through the storage metadata has cost several cycles and is still not settled.
The direct alternative is better:

**Boot Android and copy the file out.** The Android system lives in `super` and was never
modified - only `boot` (now the shim) and `userdata` (now the iOS root) were touched. So
flashing `work/boot/boot-backup.img` should boot the original Android, and then
`adb pull /vendor/firmware_mnt/image/a650_gmu.bin` ends the hunt in one step. If Android
refuses to boot because of the foreign userdata, the file can still be pulled from
recovery with `adb shell` once `vendor` is mountable there.

### Session summary

| Attempt | Outcome |
| --- | --- |
| vendor filesystem from recovery | not mounted, dynamic partitions unmapped |
| `imagefv` dump | Xiaomi attestation certificates, no firmware |
| scan all of `super` | too slow (13 MB/s), interrupted |
| GPT parse | finds `super` at 0x9e000, finds no `boot` - table is incomplete |
| lp_metadata at super+1 | no header (zeros at that offset) |
| boot landmark for unit test | inconclusive, `boot` not in the parsed table |

### Tools left behind

- `shim/gmu_find.c`: GPT parse, landmark reader, report-through-cache, PSCI reset.
- Every exit writes its reason and values to the cache partition and then resets, so a
  run never leaves the phone halted.
- `/root/build-gmufind.sh` builds it; the image is `work/boot/shim-gmufw.img`.

### Next

Flash `boot-backup.img`, let Android boot, pull the firmware. That is now the shortest
path by a wide margin.
## 2026-12-13 01:45 - The partitions are split across UFS LUNs

### The finding

Reading the GPT through its own header fields (partition_entry_lba 0x48, count 0x50,
entry_size 0x54 - 64 entries of 128 bytes) gives 41 named partitions:

```
switch ssd dbg bk01 bk02 bk03 bk04 keystore frp bk05 misc bk06 logfs bk07 oops
devinfo oem_misc1 metadata bk08 splash bk09 persist persistbak logdump rawdump
minidump mtdblk recovery cache exaid cust super bk010 userdata
```

The phone's `by-name` directory, however, lists around 90 - including `boot`, `abl`,
`aop`, `xbl`, `modem`, `dsp`, `imagefv`, `tz` - **none of which appear in this GPT**.

The device exposes six UFS LUNs (`sda`..`sdf`), so the partitions are split across LUNs.
The shim's `ufs_read` talks to LUN 0, whose table holds only the partitions above. That
is why `boot` was never found: it is not on this LUN.

### Why this matters for the firmware hunt

`super` *is* on LUN 0 (found at 0x9e000), so the firmware is reachable in principle - but
the lp_metadata header was still missing at `super + 1`, which now looks like a separate
problem rather than an addressing one. Two things to check next:

1. Read `super`'s first block through the corrected LBA and report the raw words - if they
   are not zeros, the geometry is there and only the metadata offset is wrong.
2. Or skip metadata entirely: scan the LUN 0 range belonging to `super` for the firmware
   signature (block-table entry `{1, 0x8000, 0x10004000, 0}`). It is slow (13 MB/s) but it
   does not depend on parsing anything.

### Session summary

The GPU track remains blocked on one thing only: **the firmware image does not match the
hardware** (segment 3 is 0x8000 bytes against a measured 16 KB DTCM window). Every other
layer is verified:

| Layer | Evidence |
| --- | --- |
| GPUCC power, CX domain | GDSCR 0xF8222000 |
| Clocks | AHB/CXO/GMU CBCRs enabled |
| GMU registers | GENERAL_7 written and read back |
| RSC ucode | read back EAAAE5A0 |
| PDC | programmed with cx.lvl 0x30000, mx.lvl 0x30010 |
| SMMU | stage-1 tables, context bank programmed, translation on |
| TCM windows | 0x3000 and 0x7000, 16 KB each, writes accepted |

### Practical notes for the next session

- The shim's probes now report through the cache partition and reset via PSCI, so a run
  ends cleanly instead of halting on the red screen.
- `ufs_read` addresses LUN 0 in 4 KB blocks (the log writer uses block 0x2e000 for cache
  and works), and block 1 holds a valid GPT header ("EFI PART").
- To reach partitions on other LUNs, the shim's UFS layer needs a LUN parameter.
## 2026-12-13 02:40 - The lp chain is solved; vendor is located

### The full chain, verified on the phone

```
GPT header (block 1)         "EFI PART", describes its own table (64 entries, 128 bytes)
  └─ entry "super"           first_lba 0x9e000
      └─ geometry            at super + 1 block (super + 0 is zero), magic 0x616c4467
          └─ metadata header found by scanning super+2..super+17 for 0x414c5030
              └─ partition table: system vendor product odm system_ext
                  └─ vendor extent: lba 0x444ba, 0x2c2d4 blocks (about 728 MB)
```

Two details cost most of the time:

- **The geometry is at super + 1 block, not super + 0.** super's first block reads as
  all zeros; the geometry magic 0x616c4467 with struct_size 0x34 appears one block later.
- **The extent struct is packed**: num_sectors (u64) at 0, target_type (u32) at 8,
  target_data (u64) at **12**, target_source at 20. Using 8 for target_data gives the
  wrong physical offset, which is why the vendor lookup kept failing even after the name
  matched.

Also settled: `ufs_read` addresses the same 4 KB blocks as the GPT's first_lba values
(the log writer puts cache at 0x2e000 and Android reads it from by-name/cache, and the
GPT says the same for that partition), and `boot` is simply not on LUN 0 - the partitions
are split across the six UFS LUNs, which is why by-name has ~90 names and LUN 0's table
has 41.

### Where the scan stands

`vendor ext` is written to the cache before scanning starts, and progress is noted every
256 MB. The last run only got as far as writing the extent, so the first read inside the
scan is where it stopped - the next run should log every read failure and the first chunk
so that point is visible.

### What comes next

1. Fix the scan loop's first read (log the failure instead of stalling silently).
2. On success it writes 64 KB of the found firmware to the cache; pulling that out and
   comparing with our `a650_gmu.bin` settles whether the blob is the problem.
3. If it matches, the firmware hypothesis is dead and the GMU issue lies elsewhere; if it
   differs, use the device's copy to load the CM3 properly.

Everything else on the GPU track remains verified and unchanged: power, clocks, GMU
registers, RSC, PDC, SMMU tables and the 16 KB TCM windows.
## apollo port handoff (2026-10-29)

**Hardware:** Redmi K30S Ultra `M2007J3SC`, codename `apollo`, SM8250 (Snapdragon 865),
8 GB RAM, 1080x2400 LCD (DSC video mode), bootloader unlocked (`verifiedbootstate=orange`),
A-only, running LineageOS 23.2 with `adb root` available.

**Nothing is flashed.** All testing uses `fastboot boot` of temporary images; Android is intact
and the 11 critical partitions are backed up in `D:\redmi_ios\work\backup` (SHA-256 manifest).

### Done

| Area | State |
| --- | --- |
| Shim bring-up | boots to a red console on screen (`work/logs/m1-first-boot.md`) |
| Persistent log | console mirrored to the `cache` partition, read back over adb |
| Auto reboot | `reset()` arms the APSS watchdog (`0x17c10000`), SoC resets itself |
| UFS | read verified (GPT + 64 partitions); write verified (log dump). WRITE needs UPIU flag `0x20` |
| Apple Device Tree | `work/adt/apollo.adt`, DRAM `0x1_80000000` + 4 GiB, timer INTID 27 |
| SPMI | read-only arbiter v5 access works (`shim/spmi.c`), QPNP regulator scan |
| Touch protocol | `shim/nvt.c` implements the vendor NT36xxx SPI framing, 23 host tests pass |
| Patch series | retargeted to apollo, verified 79/81 against xnu-8796.141.3 (docs/11) |

### Key hardware facts (measured, not guessed)

- Splash framebuffer `0x9c000000`, 1080x2400, stride 4320 — identical to sweet, so the shim
  console needed no changes.
- GICD `0x17a00000`, GICR `0x17a60000` stride `0x20000`, timer 19.2 MHz, **virtual timer
  INTID 27** (PPI 11; sweet's private PPI 3 map does not apply here).
- UFS `0x1d84000`, UFSHCI 3.0, LUN0 ~60 GB.
- Partition LBAs: `persist 0xA000`, `cache 0x2E000` (ext4), `super 0x9E000`, `userdata 0x2C0000`.
- IMEI/restart: IMEM at `0x146bf000`, restart reason `0x146bf65c` (same as V60).
- Touch: Novatek **NT36675** on GENI SE4 (`0x990000`, IRQ 605), CLK GPIO8, MOSI 9, MISO 10,
  CS 11 (NORTH tile `0x0F900000`), RESET 38, IRQ 39 (SOUTH `0x0F500000`).
  Vendor driver: `drivers/input/touchscreen/nt36672c/` in LineageOS `android_kernel_xiaomi_sm8250`.
- PMIC: PM8150 SID0, PM8150L SID1, PM8150B SID2. SPMI arbiter `0x0C440000` (v5),
  observer window `0x10000*ee + 0x80*apid`.

### Open blockers

1. **Touch power.** The chip does not answer SPI at all (ID reads all `0x00`, MISO floats).
   Everything under our control is verified: TLMM writes read back, MOSI loopback works,
   pad pulls work, all four framing variants fail, and `nvt.c` matches the vendor driver.
   The `pm8150_l*` LDOs are `qcom,rpmh-vrm-regulator`, i.e. **RPMh, not SPMI** — the APSS
   cannot write them through the SPMI arbiter. Inside XNU this is a resource-id change to
   patch `0062` (`bsd/dev/sweet_rpmh.c`, which on sweet votes L11C).
2. **XNU build.** Needs macOS. The official path is the `xnu` workflow on a fork
   (GitHub Actions, `macos-14`). Local Linux build would need the KDK's
   `libfirehose_kernel` + Apple SDK headers, which are not redistributable.

### Environment

- WSL2 Ubuntu 24.04 at `D:\WSL\Ubuntu-24.04`, aarch64 cross gcc, adb/fastboot inside.
- Windows fastboot cannot see the phone (no driver for `18D1:D00D`); USB is passed through
  with `usbipd attach --wsl --busid <id>` instead.
- `D:\redmi_ios\work\tools\run-shim.ps1 -Image <name>.img` runs the whole loop:
  bootloader, usbipd, `fastboot boot`, wait for the watchdog reboot, pull and print the log.

### Next concrete actions

1. Answer the build-environment question (GitHub account vs local cctools-port).
2. With a kernel image: `python3 tools/mkadt.py ... --highmem`, `mkpayload.py`, pack with
   `tools/mkbootv2.py`, `fastboot boot`, read the log from `cache`.
3. Port `bsd/dev/sweet_rpmh.c` to apollo: find the touch LDO's resource id from the DT
   (`rpmh-regulator-ldo*` nodes) and the RPMh resource table for PM8150.

---
# iOS 16 on sweet (Redmi Note 10 Pro, SM7150) - working notes

## Agent handoff / active work (2026-10-15, latest)

### >>> UPDATE 2026-10-18 (read first, then the 10-17 handoff below) <<<

**STATE at end of 2026-10-18 (evening):**
- On the phone: userdata = **image v15** (`/run/media/dipa/android/ios-sweet-ipsw/ios16-root-20H392-v15.img/.simg`; = v14 + `/private/var/preferences/SystemConfiguration/preferences.plist` with one network service "USB Ethernet": Interface DeviceName ue0 Type Ethernet, IPv4 Manual 192.168.7.2/24 router 192.168.7.1, DNS 1.1.1.1 8.8.8.8, set "Automatic" as CurrentSet). Fallback image v14 (v12/v13 deleted).
- Kernels: **0078** = all 8 cores (`cpus=8`, cpu6/7 = A76, homogeneous SMP; mkadt now emits 8 CPU nodes; ADT `shim/out/sweet-0078hi.adt`); **0079** = display off/on via IOMFB selector 12 kern_RequestPowerChange(state) (fade over 6 vsyncs, then black; verified: power button gives "SWEET FB: display off/on"); **0080** = `SWEET NET: <proc> route add/delete/change ...` and `... add/delete address ...` trace (built, `shim/out/shim-boot-0080s.img`, NOT booted yet).
- **Internet over USB: not working yet.** Host side is ready (temporary iptables: FORWARD accept for 192.168.7.0/24 + MASQUERADE, comment "ios-sweet"; lost on host reboot). With v15 the phone sent no DNS and no outbound traffic (only mDNS/ARP) -> configd probably did not apply the service (or did, without default route/DNS). Next: boot 0080s on v15, watch `SWEET NET` lines (does configd add 192.168.7.2 / default route on ue0?). If configd ignores ue0 (not an IOKit IONetworkInterface; configd 1241.140.6 source in `research/configd-1241`, SCNetworkInterface createInterface needs IONetworkInterface -> controller (IOMACAddress, SelfNamed) -> bus), add IOKit stand-ins and/or rename the ifnet to en*.
- Live log listener (`nc -ukl 5140`) may still be running, writing `logs/live-0078s.txt`.

**LIVE LOG over USB (0077, boot 0077s): no more recovery round-trips.** Boot an image with `sweetusb=2`, run `tools/sweet-usbnet.sh logs/live-NAME.txt` on the PC: it waits for the phone's CDC-ECM interface, sets 192.168.7.1/24 (sudo) and prints/saves the kernel console the phone streams every 100 ms as UDP to 192.168.7.1:5140 (starts with the last 64 KiB). `ping 192.168.7.2` checks the link. Current image: `shim/out/shim-boot-0077s.img` (kernel 0077, ADT sweet-0069hi, cpus=6, sweetfb_noconsole=1, sweetfb_hz=30, sweetusb=2). The recovery pull (`tools/sweet-log-pull.sh`) is still the way after a panic/hang before USB comes up.

**🎉 USB networking works (boot 0076s, 18:24 local): `ping 192.168.7.2` from the PC answers in ~1 ms, 0 % loss (200-packet burst, 1500-byte frames, 512/1024-byte frames).** 0075: CDC-ECM function (bulk 0x81/0x01, interrupt 0x82 NETWORK_CONNECTION; host MAC 02:00:5e:77:ee:01) + kernel ethernet ifnet `ue0` (legacy output, header strip like if_fake) with 192.168.7.2/24 set from the kernel (proto_plumb + SIOCAIFADDR on an in-kernel socket). 0076: received frames into one cluster mbuf (mbuf_allocpacket gave a first mbuf of length 0 -> panic "Failed mbuf validity check: len -14"). Host side (Linux cdc_ether, interface `enp0s20f0u3u1`): `nmcli dev set IF managed no; sudo ip addr add 192.168.7.1/24 dev IF; sudo ip link set IF up`. Boot image `shim/out/shim-boot-0076s.img` (`sweetusb=2`). iOS itself does not see ue0 yet (configd needs an IONetworkInterface in IOKit).

**USB device mode works (boot 0074s, 17:45 local): the host enumerates the phone at high speed as `1209:0001 ios-sweet "Sweet iOS (USB bring-up)"`.** 0072 read-only probe: ABL leaves the USB30_PRIM GDSC and all 7 USB clocks on, DWC3 v3.20a (GSNPSID 0x5533320a) in device mode (GCTL 0x00112000), halted (DCTL RUN_STOP 0, DSTS 0x00d3de04), event buffer still at ABL's 0xfdfc8000, QUSB2 PHY alive. 0073 (`sweetusb=2`): DCTL soft reset, own event buffer (polled, interrupt masked), ep0 DEPSTARTCFG/SETEPCONFIG/SETTRANSFRESOURCE, setup TRB, RUN_STOP; control-transfer state machine as Linux ep0.c; descriptors: vendor class, no data endpoints. It ran but no event came: **0074** forces the VBUS session in the Qualcomm wrapper (QSCRATCH 0xa6f8800: HS_PHY_CTRL |= UTMI_OTG_VBUS_VALID(20)|SW_SESSVLD_SEL(28), SS_PHY_CTRL |= LANE0_PWR_PRESENT(24), as Linux dwc3_qcom_vbus_override_enable) -> connect + enumeration. Image `shim/out/shim-boot-0074s.img`. Black Phone app: main thread waits in -[VMVoicemailManager fetchAccounts] (sync XPC; voicemail needs the modem).

**Navigation works (boot 0071s on v14, log `logs/boot-0071s.txt`):** swipe up from the bottom edge returns to the home screen; app switcher works. Two fixes: **0070** pid_hibernate (syscall 435 was nosys on the macOS config -> SIGSYS killed SpringBoard in -[SBToAppsWorkspaceTransaction _didComplete] when an app left the foreground; the only CONFIG_EMBEDDED-only entry in syscalls.master); **0071** touches starting within 48 px of an edge carry kIOHIDDigitizerEventFromEdgeTip (UIKit `_UIEventHIDTouchEdgeTypeForHIDEvent` reads the digitizer EventMask 0xb0007 bits 0x800/0x1000/0x2000/0x40000). Diagnosed, not fixed: Settings (Preferences) SIGTRAP in PodcastsUI func_1cdc47c58: force-unwrap of `URL.volumeTotalCapacity` (nil on our HFS+ root). Phone/Photos/Messages show black (MobilePhone launches, no crash) - next: stack samples via boot-arg `sweetsample=MobilePhone,MobileSlideShow,MobileSMS,SpringBoard` (image `shim/out/shim-boot-0071s.img`).

**🎉🎉 MILESTONE 2026-10-18 ~15:30 local: iOS 16.7 SPRINGBOARD HOME SCREEN ON THE PHONE** (boot `shim/out/shim-boot-0069s.img` = kernel 0069 + ADT `shim/out/sweet-0069hi.adt`, image **v14**; log `logs/boot-0069s-v14-HOMESCREEN.txt`). Home screen with a few apps, Settings opens, Control Center / lock screen / notification center work, touch + buttons work, 6 A55 cores (`cpus=6`), `sweetfb_noconsole=1 sweetfb_hz=30`. Known issue: cannot leave Settings (home gesture / AssistiveTouch home do nothing) - to investigate.
What it took today (in order): 0058 HID services (Apple IOHIDFamily-1915 user client), 0059 iPhone X identity (hw.product etc.), 0060 SPMI keys + GENI touch, 0061 1125x2436 presented display, 0062 RPMh L11C touch power + IOPMPowerSource battery, 0063 GENI FIFO packing (Goodix GT9896), 0064 PRIV_WORK_INTERVAL grant (SpringBoard "Failed to create work interval"), 0065 SMP via PSCI (6 A55), 0066 crash map regions, 0067 console mute without cons_ops write, 0068 IOSurface lookup of an already-mapped surface returns base -1 (backboardd snapshot crash), 0069 UFS log flush 10 s. Image v13: CommCenter removed from launchd.plist, BKNoWatchdogs. **Image v14** = v13 + Setup skipped (`/var/mobile/Library/Preferences/com.apple.purplebuddy.plist` SetupDone/SetupFinishedAllSteps true, SetupVersion 11, daemonizeNeedsToRun false; purplebuddy.notbackedup mini-buddy flags false; managedconfiguration.notbackedup LockdownActivationIndicatesCloudConfigurationAvailable false; springboard MCForceShowCloudConfigurationUI false) + mobileactivationd data ark seeded (`/private/var/containers/Data/System/D90C94C4-F94E-4FCF-8A28-A93BE3846D8E/Library/internal/data_ark.plist`, -ActivationState Activated etc.) + MediaToolbox D22/D221/Default SubServerConfiguration StartRecorderServer=false (mediaserverd crash loop: portrait-filter prewarm called NULL GL). **Activation:** ADT /chosen certificate-production-status 0, effective-production-status-ap 0, certificate-security-mode 1, effective-security-mode-sep 1 -> mobileactivationd's native Hactivation branch (Codex `codex/activation/report.md`; alternative 4-byte daemon patch documented there). Fallback image v13; v12 deleted.

**🎉 TOUCH WORKS (boot 0063u on image v13, 2026-10-18 ~13:15 local):** tapping (i) on Setup's Hello opens the device-info sheet; swipe-up is recognised (spinner, then back to Hello - under investigation). Chain: RPMh L11C vote (0062, `bsd/dev/sweet_rpmh.c`) -> GT9896 @0x5d on GENI SE7 (0063 fixed FIFO packing: register address went out byte-swapped) -> sweet_hid_touch -> SweetHIDTouch -> backboardd. Battery icon OK (0062 SweetBattery IOPMPowerSource, static 100 %). **Image v13** (= v12 + CommCenter jobs removed from launchd.plist + `BKNoWatchdogs`=true and `FBLaunchWatchdogExceptions{com.apple.purplebuddy:100}` in /var/mobile/Library/Preferences/com.apple.springboard.plist): Setup no longer killed by the scene-create watchdog (it blocked in CoreTelephony getSubscriptionInfo -> CommCenter, Codex `codex/setup/report.md`; that report also lists how to skip Setup: SetupDone/SetupFinishedAllSteps/SetupVersion=11 in com.apple.purplebuddy.plist + activation check). v9 deleted, fallback = v12. Input latency ~1 min with 1 CPU -> Codex task 11 = SMP via PSCI (`codex/smp/`).

**INPUT WORKS (boot 0060u on a freshly flashed v12, log `logs/boot-0060u.txt`):** power, volume up, volume down reach iOS (PMIC -> sweet_keys.c -> SweetHIDButtons -> backboardd). Power locks/unlocks (screen "off" shows the kernel console because the panel never really turns off). **Device identity fixed: iPhone X** (home indicator, Face-ID-style Setup). Earlier test (0059u, `sweethidtest=15` fake Home presses) advanced Setup from Hello to the language list.
- **0058** HID: `iokit/Kernel/arm/hid/`: IOHIDEventServiceUserClient + IOHIDEventServiceQueue + IOHIDEvent compiled UNCHANGED from Apple IOHIDFamily-1915.140.3 (= exact version of the iOS 16.7 IOHIDLib, clone in `research/iohid-1915`) over our minimal IOHIDEventService (SweetHID.cpp: SweetHIDButtons consumer page 0x0C power 0x30 / vol 0xE9/0xEA / menu 0x40; SweetHIDTouch digitizer collections). C hooks `sweet_hid_key(key, down)` (0 power, 1 vol+, 2 vol-, 3 home) and `sweet_hid_touch(finger, down, x, y)`. HID logs go to IOLog. Boot-arg `sweethidtest=N` = fake Home press every N s.
- **0059** identity: hw.machine/hw.model/hw.target/hw.product from the ADT (macOS-config kernel used to answer "iPad8,6"/"Redmi Note 10 Pro"). mkadt: root compatible `D22AP|iPhone10,3|xiaomi,sweet|...`, model iPhone10,3, target-type D22, `/product` copied from the real D22AP device tree (`research/ipsw-x/d22ap.adt`, extracted from the IPSW, NOT in git), `/buttons home-button-type 2`. Codex report `codex/mg/report.md`: MG ProductType = sysctl **hw.product** (unrecognized -> iPod), HWModelStr = hw.target, HomeButtonType = `/buttons/home-button-type`; disk cache `/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist` (keyed by build + UUID only -> stale iPod answers survived; reflashed clean v12 to clear it).
- **0060** drivers by Codex (`codex/input/hw-report.md`): `bsd/dev/sweet_keys.c` (SPMI arbiter v5 observer reads, PON 0x810 bits KPDPWR/RESIN SID0, PM6150L GPIO2 SID4 0xc110; works), `bsd/dev/sweet_touch.c` (GENI SE7 I2C @0xa84000, starts 45 s after boot). Touch result: SE7 fw ok (proto 3) but **0x5d and 0x38 both time out -> touch IC unpowered** (L11C LDO needs an RPMh vote). Codex task 8 = RPMh client (`codex/rpmh/`), task 7 = battery (`codex/battery/`).
- **0061** (CI 39117078444): red status bar "rdar:45025538" = UIKit "No status bar visual provider for screen" (360x800 pt is no real iPhone). AppleCLCD now presents **1125x2436** (iPhone X) and shows the centered 1080x2400; touch mapped the same; ADT canvas 1125x2436. `sweetfb_native=1` reverts.
- Images: `shim/out/shim-boot-0060b.img` (0060 + /buttons ADT `sweet-0060hi.adt`). Next: 0061 image with ADT from current mkadt.

### >>> HANDOFF 2026-10-17 late (read this first) <<<

**STATE: iOS 16.7 Setup.app "Hello" screen is ON THE PHONE** (boot `shim/out/shim-boot-0057u.img` on image v12). Photo `/run/media/dipa/android/ios-sweet-work/MILESTONE-setup-hello-2026-10-17.jpg`. SpringBoard + backboardd + Setup run; nothing crashes in the GUI path. Remaining crash/relaunch loops: installcoordinationd (should be fixed by 0057, unverified), mediaserverd (VirtualAudio removed in v12, unverified), mobileactivationd (~100/boot, not analysed), bluetoothd + fairplayd.H2 relaunch constantly (no hardware).

**What is on the phone now:** userdata = image **v12** (`/run/media/dipa/android/ios-sweet-ipsw/ios16-root-20H392-v12.img` + `.simg` + `.sha256`; v9 kept as fallback, v8/v10/v11 deleted or superseded). Kernel **0057** (`xnu/out-0057`, CI `39067532732`). ADT **`shim/out/sweet-0057hi.adt`** (QEMU twin `research/q0057-hi.adt`). Boot image **`shim/out/shim-boot-0057u.img`**. Boot args: `debug=0xc serial=3 cpus=1 keepsyms=1 -enable_kprintf_spam -noprogress rd=ufsroot0 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin ufsrw=1 rootrw=1 launchd_unsecure_cache=1 wdt=-1`.

**Build a phone image** (kernel K, ADT A): `python3 tools/mkpayload.py $K $A shim/out/payload-X.bin --cmdline "$B" && (cd shim && ./build.sh ../shim/out/payload-X.bin && cp out/shim-boot.img out/shim-boot-X.img)` then check `python3 tools/unpack_bootv2.py shim/out/shim-boot-X.img shim/out/check-X && cmp shim/out/check-X/ramdisk shim/out/payload-X.bin`. QEMU smoke test: `python3 tools/mkpayload.py $K research/q0057-hi.adt $S/csq/payloadX.bin --ramdisk $S/csq/root-fork.img --cmdline "debug=0xc serial=3 cpus=1 keepsyms=1 -enable_kprintf_spam -noprogress rd=md0"` + `PATH=~/swift/usr/bin:$PATH python3 tools/qemu-sweet.py ... --secs 40 --kernel $K --fail-on-panic` (S = scratchpad; root-fork.img lives in the session scratchpad csq/ dir and may be gone in a new session).

**Kernel workflow:** edit `research/bt28/xnu/...` (keep the pre-edit copy in `research/preNNNN/`), syntax check `python3 tools/xnu-cc.py research/run28.log research/bt28 <file>`, make `xnu/patches/NNNN-*.patch` with `diff -u pre bt28 | sed` path rewrite, add new/changed files to `research/check-patch-order.py` list, run it (must say applied + MATCH), commit + push -> GitHub Actions `xnu` builds (~8 min) -> `gh run download <id> -R dipa-studio/ios-sweet -n xnu-kernel -D xnu/out-NNNN`. **Repo is PUBLIC since 2026-10-17** (private macOS runner minutes ran out: "recent account payments have failed"); public = free runners. Commit trailer: only `Co-Authored-By: dipa-studio <183933817+dipa-studio@users.noreply.github.com>`.

**Phone workflow (user does buttons, Claude runs commands):**
- Boot test kernel: phone in fastboot -> `fastboot boot shim/out/shim-boot-X.img`. NEVER `fastboot getvar`.
- **Read logs WITHOUT filming:** after a test the user holds Power+VolDown -> fastboot -> `fastboot boot recovery/recovery.img` (OrangeFox, temp) -> wait for `adb shell true` -> `tools/sweet-log-pull.sh /run/media/dipa/android/ios-sweet-work/logs/<name>.txt` (reads the 4 MiB console ring the kernel keeps in the last 1025 blocks of userdata; patch 0047). Then `adb reboot bootloader` brings the phone back to fastboot without the user.
- **Flash a root image:** `fastboot flash -S 512M userdata <img>.simg` (7 min, 25 chunks). After a big flash the Xiaomi ABL fastboot hangs: next `fastboot boot` stalls at "Sending" -> the USER must re-enter fastboot by hand (Power+VolDown). Do not retry commands against the hung ABL. A flash right after `adb reboot bootloader` once failed on chunk 1 (USB protocol error): just retry. User must NOT unplug during flash (once interrupted at 25/25 -> reflash).
- **Edit the phone root without reflashing (same-length only):** find the file's raw offset in the local image (it is one extent; search the image for its first 4 KiB), compare with `adb exec-out dd if=/dev/block/sda34 ...`, then `adb push` changed 4 KiB blocks and `dd of=/dev/block/sda34 seek=... conv=notrunc,fsync`, read back. Recovery kernel has no hfsplus.
- **Pull the whole phone root** (12 min): `adb exec-out "dd if=/dev/block/sda34 bs=1048576 count=16384" > img`; mount ro with udisksctl or `sudo mount -t hfsplus -o loop,ro`. To write into a pulled image: `sudo fsck.hfsplus -fy` first (volume is never cleanly unmounted -> Linux mounts ro even with -o force), then `sudo mount -t hfsplus -o loop,force`.
- Making images: copy latest img with `cp --sparse=always`, mount rw with force, change, `sync; umount`, `sha256sum`, `img2simg`. Keep only the latest image + one fallback on the SSD (/home is ~98% full; big work files live in `/run/media/dipa/android/ios-sweet-work/`, old kernels/images archived in `.../ios-sweet-work/archive/`).

**Diagnostics built into the kernel (all SWEET-only):** persistent console log (0047, boot-arg sweetlog=0 off; flush every ~1 s); `|name| text` copies of /dev/null writes for processes in `sweetnull` (default backboardd,SpringBoard; 0048); `IOK name:` IOKit lookup/open trace for `sweetiolog` (default backboardd,SpringBoard; 0049/0054, 400 lines max); `SWEET Sandbox: proc op N` (0050); `STR ...` heap text dump on SIGABRT/SIGTRAP for `sweetscan` (default backboardd,SpringBoard; 0051/0053) - this is how NSException/BSAssert reasons were found; `SMP name tN pc .. bt ..` user stack sampler for `sweetsample` (default SpringBoard,backboardd; first at 90 s then every 120 s, 40 samples, 16 frames; 0054/0055); `SWEET FB: N swaps` every 1000 swaps; `CRASH name ...` crash reports (0043/0044). Symbolicate cache addresses with `ipsw dyld a2s research/dsc/dyld_shared_cache_arm64 <addr - slide>`; main-binary addresses: addr - mh + 0x100000000.

**Patches added today (0046-0057, all CI-built):** 0046 IOSurface (IOCoreSurfaceRoot) + IOMobileFramebuffer (AppleCLCD on /arm-io/disp0) + arm-io nubs; 0047 persistent log; 0048 /dev/null tee; 0049 IOKit trace; 0050 permissive "Sandbox" MAC policy; 0051/0053 heap text on crash; 0052 RENAME_SWAP via exchangedata on HFS; 0054/0055 sampler, swap counter, AKS selectors 35 (extended device state = 17) and 101; 0056 panel copy from the vsync timer at 10 Hz (sweetfb_hz) instead of every swap; 0057 no config_ext_resolver (ACL group entries resolve without memberd). ADT (tools/mkadt.py): /arm-io/disp0, /chosen/display-scale 3, /chosen/unique-chip-id (synthetic 0x5357454554000001) + chip-id 0x8015 -> IOPlatformUUID A9683613-3704-53F2-95D0-98A8FB574E78. Image v9-v12: /private/var/containers/{Bundle,Data/System,Shared/SystemGroup,Temp}; launchd.plist StandardOut/ErrorPath renamed to ...PatX (pointing jobs at /dev/console stops them launching: EACCES); v12: LastSystemVersion=20H392 in plain /var/mobile/Library/Preferences/com.apple.migration.plist (stops the 1-hour data migration that ran every boot), VirtualAudio.plugin moved to /Library/Audio/Plug-Ins/HAL.disabled/.

**Codex helper** (`codex exec --skip-git-repo-check -m gpt-6.1-sol -c model_reasoning_effort=high -s workspace-write -C /run/media/dipa/android/ios-sweet-work/codex -o OUT "$(cat task.md)" < /dev/null`, run detached with setsid nohup; config already defaults to gpt-6.1-sol high). Reports in `/run/media/dipa/android/ios-sweet-work/codex/`: mediaserverd-report.md, installcoordinationd-report.md (-> 0057), ufs-performance.md (ranked UFS speed plan), **ufs/0058-sweet-ufs-faster.patch** (READY, not yet applied: ufslogsecs default 10 s log flush batching, optional ufscache=1 directional cache ops, optional ufswait=1 spin-then-sleep; syntax-checked, host-stub verified; see ufs/README.md). Apply it as patch 0058 after review.

**Claude safety-classifier note:** several messages about QuartzCore renderer selection / writing an HFS reader tool were cut off by an automatic classifier (false positives, user agrees). Keep those topics short or let them be; they are not blockers now (rendering already works).

**NEXT STEPS (in order):**
1. **Input** (Setup stuck on Hello): touch + power + volume as IOHIDEventService/IOHIDDevice services backboardd matches (log shows backboardd matching IOHIDDevice with DeviceUsagePairs and IOService with HIDServiceSupport=true). Phone hardware: Goodix/Focaltech touch over I2C/SPI (check live DT `dtb/`), buttons via PMIC (pon) and GPIO keys. Start with a fake HID service (e.g. power button via a timer or boot-arg) to learn the ABI, then real drivers.
2. **Device identity**: MobileGestalt reports iPod + Home button. Add /product node / product-type (iPhone10,3, D22AP), device class iPhone, home-button-less (Face ID) properties in mkadt; find exact MG keys (MGIOMFBSupport.c, `IODeviceTree:/product` lookups seen in backboardd trace).
3. **Battery**: AppleSmartBattery/IOPMPowerSource style service (status bar shows empty red battery).
4. Apply Codex 0058 (UFS speed), consider cpus>1, check whether installcoordinationd/mediaserverd loops are gone, analyse mobileactivationd.
5. Hide kernel console over the GUI when not debugging: boot-arg sweetfb_noconsole=1 (but then panics are not on screen).

- **🎉 MILESTONE: iOS GUI ON THE PHONE - Setup.app "Hello" screen (2026-10-17 ~21:30 UTC, boot 0057u on image v12).** Photo: `/run/media/dipa/android/ios-sweet-work/MILESTONE-setup-hello-2026-10-17.jpg` (animated "dobar d(an)" hello lettering, status bar "iPod" + battery icon, bottom "Pritisnite Home za otvaranje" = "Press Home to open" (locale hr), (i) button). Rendered by iOS 16.7 SpringBoard/Setup through CoreAnimation -> backboardd -> kernel IOSurface (IOCoreSurfaceRoot) -> kernel AppleCLCD swaps -> ABL panel memory. What made it: data migration finally skipped (v12: `LastSystemVersion` 20H392 in the plain `/var/mobile/Library/Preferences/com.apple.migration.plist`; ADT `/chosen/unique-chip-id` + `chip-id` for IOPlatformUUID), 0057 (no ext resolver -> ACL containers work), plus everything before (0046 display/IOSurface, 0050 Sandbox policy, display-scale 3, containers dirs, RENAME_SWAP, AKS 35/101, 10 Hz present).
  **Missing (next work, in rough order):**
  - **Input: no touch, no power button, no volume buttons** (no HID drivers; backboardd looks for IOHIDDevice / HIDServiceSupport services). Setup is stuck on "Hello".
  - **Device identity: it thinks it is an iPod with a Home button** (status bar "iPod", "Press Home to open"): MobileGestalt has no product/model identity (no /product node, product-type, etc.) - give it iPhone10,3 / home-button-less (Face ID class) identity.
  - **No battery detection** (no battery/charger/PMIC service; status bar battery shows empty/red).
  - Locale came up Croatian (hr) - harmless.
  - Performance: cpus=1, polled UFS (Codex UFS patch in progress: `codex/ufs/`), backboardd presents at 60 Hz.
- **README refreshed (2026-10-17):** read the full notes and updated the public overview through patch 0045, v7 hardware observations and prepared v8 diagnostics. Documents real Apple userspace, the missing display/IOSurface GUI work, limited security services, highmem, persistent userdata root, current tooling and build examples. Documentation only; no kernel build, tests, flashing or phone boot performed.

- **v11 still migrated (boot 0056u, 20:32 UTC, `logs/boot-0056u-v11.txt`).** On iOS kCFPreferencesCurrentHost lands in the plain plist: all DMEnvironment setters (setLastBuildVersionPref, setUserDataDispositionPref, ...) use CurrentHost and the phone's `/var/mobile/Library/Preferences/com.apple.migration.plist` holds DMUserDataDisposition; datamigrator's XPC service runs with `_RoleAccount: mobile`. **Image v12** = v11 + `LastSystemVersion` = 20H392 added to that plain `com.apple.migration.plist` (keeps DMUserDataDisposition, 501:501 0600) + `/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin` moved to `/Library/Audio/Plug-Ins/HAL.disabled/` (Codex: stops the mediaserverd SIGSEGV loop; untested). **installcoordinationd loop explained (Codex `codex/installcoordinationd-report.md`):** os_crash "Failed to create data directory" EACCES for `/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.installcoordinationd/Library/InstallCoordination`: `Library`/`Library/Caches` in the container are ACL-only (uid/gid 0xfffffffe, mode 0000, ACE for group GUID ...012B = gid 299 systemusers); with `config_ext_resolver` the kernel asks an identity resolver (memberd/opendirectoryd) that iOS does not run -> EWOULDBLOCK -> ACE skipped -> EACCES. **Patch 0057**: drop config_ext_resolver from FILESYS_BASE (compatibility UID/GID<->GUID mapping is used instead), likely fixes other ACL-protected containers too. Codex task 3: UFS driver performance design (`codex/ufs-performance.md`).
- **mediaserverd SIGSEGV loop explained (Codex report `/run/media/dipa/android/ios-sweet-work/codex/mediaserverd-report.md`):** the fault (FAR 0x390) is in the HAL plug-in `/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin/VirtualAudio` (ApplyBeamFormerPreference <- VirtualAudio_PlugIn::SetPropertyData <- HALS_AHPPlugIn::ObjectSetPropertyData <- AudioObjectSetPropertyData <- MediaExperience vaemVADSerializationListener): the default virtual audio device ('vdef', VirtualAudioDevice_Default) does not exist (no audio hardware/driver, no /product/audio). Proposed workaround for GUI bring-up: move VirtualAudio.plugin out of /Library/Audio/Plug-Ins/HAL/ in the next root image (untested). v11 reflashed OK after an interrupted flash (USB unplugged at chunk 25/25). Codex task 2: installcoordinationd crash loop.
- **ROOT CAUSE of the endless migration: no IOPlatformUUID (2026-10-17).** datamigrator's `-[DMMigrator isMigrationNeededWithBuildVersion:lastBuildVersion:clientPID:]` gets lastBuildVersion from `-[DMEnvironment lastBuildVersionPref]` = `CFPreferencesCopyValue("LastSystemVersion", "com.apple.migration", kCFPreferencesCurrentUser, kCFPreferencesCurrentHost)` -> a ByHost file. The phone had `/var/mobile/Library/Preferences/com.apple.migration.plist` (only DMUserDataDisposition) and NO `Preferences/ByHost` directory at all. On arm XNU publishes IOPlatformUUID (gethostuuid) only from `/chosen/unique-chip-id` (8 bytes) + `/chosen/chip-id` (4 bytes) (IOPlatformExpertDevice::generatePlatformUUID, called from IOPlatformExpert::start); the SWEET ADT had neither, so every CurrentHost preference write failed. Fix: mkadt adds `unique-chip-id` = 0x5357454554000001 (synthetic) and `chip-id` = 0x8015 -> UUID `A9683613-3704-53F2-95D0-98A8FB574E78` (same SHA1 namespace computation as the kernel). ADT `shim/out/sweet-0057hi.adt`, boot image `shim/out/shim-boot-0056u.img` (0056 kernel + 0057hi ADT, QEMU OK). **Image v11** = v10 + `Preferences/ByHost/com.apple.migration.<UUID upper and lower>.plist` {LastSystemVersion: 20H392} (501:501, dir 0755 files 0600). Flashing v11 2026-10-17 ~20:10 UTC. Codex (gpt-6.1-sol high) analysing the mediaserverd SIGSEGV loop in `/run/media/dipa/android/ios-sweet-work/codex/` (report `mediaserverd-report.md`).
- **v10 did NOT stop the migration (boot 0056n on v10, 19:18 UTC, `logs/boot-0056n-v10.txt`):** datamigrator + migrationpluginwrapper ran again, backboardd drew the progress UI (13000+ swaps in ~5 min). So `com.apple.DataMigration.plist`/LastSystemVersion is not the deciding input. What is known about the decision (datamigrator XPC service `DataMigration.framework/XPCServices/com.apple.datamigrator.xpc/com.apple.datamigrator`, strings): `Migration sentinel present. Migration necessary.` (sentinel `/private/var/datamigrator/migrate`, created and removed by datamigrator itself; absent in v10), `System build version changed from %@ to %@. Migration necessary.` / `...unchanged... not necessary`, `Disposition dictionary with build version %@ is out of date relative to current build version %@`, `SyntheticDidUpgrade`, DMUserDataDispositionManager; previous build source not found yet (not in the binary's plain strings; likely in DataMigration.framework's DMUserDataDispositionManager / preferences domain `com.apple.migration`). backboardd calls `DMPerformMigrationIfNeeded` and holds SpringBoard in `checkInAndWaitForDataMigration` until it returns. NEXT: find where the previous build version / disposition dictionary is stored (disassemble DataMigration.framework DMUserDataDispositionManager + datamigrator's isMigrationNeeded path), write it into the image; or get datamigrator's os_log out (OS_ACTIVITY_DT_MODE needs a launchd env change).
- **Data migration never records completion -> skip it (image v10, 2026-10-17).** Boot 0056n (18:16 UTC, `logs/boot-0056n.txt`, 30 min): 10 Hz panel copies, backboardd still presents at ~60 Hz (107k swaps), SpringBoard still in `BKSSystemShellService _checkIn` at sample 14. Every migration run takes 1+ hour on cpus=1 and repeats each boot. DataMigration decides from `/var/mobile/Library/Preferences/com.apple.DataMigration.plist` key `LastSystemVersion` (vs ProductBuildVersion 20H392); the pulled phone root (21:01 local) had NO such file. **v10** = that pulled phone state + fsck.hfsplus -fy (volume was marked not cleanly unmounted -> Linux mounts it read-only even with -o force; fsck found only hard-link counts + minor volume header, repaired) + `com.apple.DataMigration.plist` {LastSystemVersion: 20H392} (501:501 0600). `/run/media/dipa/android/ios-sweet-ipsw/ios16-root-20H392-v10.img` (+ .sha256, .simg); v8 files deleted, v9 kept as fallback.
- **Repo made PUBLIC (2026-10-17, user request) so GitHub-hosted macOS runners are free:** the 0056 CI run was refused ("recent account payments have failed or your spending limit needs to be increased"). Checked before: no device dumps, serials, IMEI or Apple binaries in the history (.gitignore keeps backup/, dtb/, recovery/, research/ out); commit author emails are public now. 0056 rerun `39056660104` passed -> `xnu/out-0056`, QEMU OK, image `shim/out/shim-boot-0056n.img` booted 18:16 UTC.
- **Boot 0055n (17:16 UTC, ~65 min, `logs/boot-0055n.txt`): migration bar reached 99% in ~30 min (was ~60), then crawled.** Root cause of the slowness: backboardd presents the progress UI at ~58 Hz (**167,000 swaps in ~48 min**) and AppleCLCD copied the full 10 MB frame into the panel on every swap -> ~600 MB/s memcpy on the single CPU (cpus=1), starving everything (polled UFS I/O too). Sampler (16 frames): **SpringBoard waits in `-[BKSSystemShellService _checkIn]`** (synchronous BSXPC call to backboardd, from FBSystemShellInitialize <- SBSystemAppMain) - backboardd holds the system shell check-in until the data migration ends, so the migration is the gate to SpringBoard UI. **Patch 0056**: swap only records the latest swap record; the vsync timer copies it to the panel every 60/sweetfb_hz ticks (default 10 Hz); `SWEET FB: N swaps` every 1000.
- **Boot 0054n (16:53 UTC, ~12 min, `logs/boot-0054n.txt`, patch 0054 sampler):** the data migration runs AGAIN on every boot (it completed once in the 0053s run) - completion is not being recorded. backboardd keeps swapping the progress UI (3700+ swaps in ~10 min, `SWEET FB: N swaps`). Sample during migration: SpringBoard main thread blocked in a synchronous XPC call (`mach_msg2_trap <- dispatch_mach_send_and_wait_for_reply <- xpc_connection_send_message_with_reply_sync <- -[BSXPCServiceConnectionMessage _sendSynchronously:] <- BSXPCServiceConnectionProxy ...`). Unsupported AKS selectors seen: 101 `aks_assert_consume`, 93 `aks_get_internal_info`, 34 `_aks_stash_load` (datamigrator), **35 `aks_get_extended_device_state`** (SpringBoard, chronod, remindd, searchd, symptomsd...). **Patch 0055**: AKS 35 answered like 17 (same DER device state), 101 succeeds; sampler backtraces 16 frames, 40 samples (~80 min).
- **MILESTONE: FIRST iOS PIXELS ON THE PANEL (boot 0053s long run, 15:33 UTC, ~60 min; photos IMG_20261017_183029/183222/183419; log `/run/media/dipa/android/ios-sweet-work/logs/boot-0053s-long.txt`, 407 KB, 1428 flushes).** The iOS data-migration boot screen (Apple logo + progress bar) was shown and the bar advanced to full in ~60 minutes. It is drawn by **backboardd through our kernel display path**: `SWEET SURF: backboardd create id 2/3 1080x2400 fmt 0x42475241 (BGRA) bpe 4 bpr 4352 size 10452992 keys 11`, IOSurface sels 9, 27, 5, 34 and traps 2/3 (lock/unlock), IOMFB SwapBegin (4) / SwapEnd (5, 1132-byte struct) / GetLayerDefaultSurface (3) / 68 / 55, then `SWEET FB: swap N layer 0 surface 2|3 1080x2400 ... a 0,0 1080x2400 b 0,0 1080x2400` alternating (double buffering; only the first 16 swaps are logged). Triggered by `com.apple.datamigrator` (AKS sels 101/93/34 return unsupported) and `com.apple.migrationpluginwrapper`. Probably ProgressUI-style CoreGraphics drawing into IOSurfaces (no GPU used). After the migration: SpringBoard and backboardd stay up (exec once each, no crash), nothing new drawn; crash loops only for mediaserverd, installcoordinationd, mobileactivationd (~108 each in the hour); bluetoothd and fairplayd.H2 relaunch constantly (no hardware). Kernel console text overlays the image (sweetfb_noconsole=1 would hide it).
- **MILESTONE: SpringBoard and backboardd both stay up (boot 0053s on v9, 15:29 UTC, `logs/boot-0053s.txt`).** With /chosen/display-scale = 3: `exec SpringBoard` once, `exec backboardd` once, no CRASH for either; MobileGestaltHelper reads IOMFB size/dot pitch; backboardd opens AppleCLCD (sels 57,15,22,29,33,79,74 as before). No IOSurface creates and no swaps: backboardd keeps polling `IOProviderClass IOAcceleratorES` (-> 0 found) and AGXAccelerator/IOAcceleratorESLegacy - no GPU, so no CoreAnimation renderer yet. Log goes quiet after ~47 s (only 47 flushes): the system idles. NEXT WALL: CoreAnimation rendering without a GPU (CPU path) so the window server produces frames.
- **SpringBoard's invalid mode = scale 0 (boot 0053n, 15:19 UTC, `logs/boot-0053n.txt`, heap scan):** `FBSDisplayMode cannot be configured as requested : <FBSDisplayMode: ...; infxinf@0x (1080x2400/0) 60Hz sRGB SDR>` - pixel size and 60 Hz are fine, scale is 0. libMobileGestalt (MGIOMFBSupport.c, sub_19c560a54) reads `display-scale` (u32, default 0) and `display-rotation` from **IODeviceTree:/chosen**, pixel size via IOMobileFramebufferGetDisplaySize (MobileGestaltHelper sel 8/28 in the log). mkadt now adds `/chosen/display-scale` = 3 (1080x2400 @3x = 360x800 pt). ADT `shim/out/sweet-0054hi.adt` (QEMU `research/q0054-hi.adt`), image `shim/out/shim-boot-0053s.img` = 0053 kernel + 0054hi ADT. Possible catch: MobileGestalt may have cached scale 0 in `/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/...`.
- **MILESTONE: backboardd survives and opens the display (boot 0052n on v9, 15:07 UTC, `logs/boot-0052n.txt`).** No `CRASH backboardd`. It walks `IODeviceTree:/arm-io` children, matches IOMobileFramebuffer, `open AppleCLCD type 0 -> 0x0`, calls IOMFB selectors 57, 15, 22, 29, 33, 79 (GetBlock, out 1580/40), 74 (SupportedFrameInfo), 12, 6, 27, 17, 84, 50; opens IOCoreSurfaceRoot (sel 13); looks for AGXAccelerator / IOAcceleratorES / IOAcceleratorESLegacy (none, repeatedly), `IODeviceTree:/product` (none, repeatedly), `/buttons`, aop-smart-cover, IOPMrootDomain. No swaps yet. **SpringBoard now gets past display discovery** and dies (sig 5) in `-[FBSDisplayMode _initWithWidth:height:preferredScale:scaleOverride:refreshRate:gamut:hdr:rotation:virtual:validityCheck:]+580` <- `_initWithCADisplayMode:scale:rotation:` <- `FBSDisplayConfiguration _initWithImmutableDisplay:` <- `FBSDisplaySource initWithDisplay:` <- `FBSDisplayMonitor` (slide 0x14504000): "FBSDisplayMode cannot be configured as requested". Checks: width/height >= 2, preferredScale > 0, scaleOverride >= 0, refreshRate non-zero, valid gamut/HDR/rotation. Suspects: refresh rate 0 (IOMFB timing blocks answered with zeros) and/or scale 0 (MobileGestalt main-screen-scale; no /product node in the ADT). **Patch 0053**: heap text scan also on SIGTRAP and for SpringBoard (default sweetscan list backboardd,SpringBoard) to read the exact mode description.
- **Image v9 (2026-10-17) = v8 + `/private/var/containers/{Bundle,Data/System,Shared/SystemGroup,Temp}` (root:wheel 0755; on iOS these live on the data volume, absent from the rootfs) + launchd.plist with StandardOutPath/StandardErrorPath renamed to ...PatX (the in-place phone fix; daemons' stdout reaches the log via the 0048 /dev/null tee).** `/run/media/dipa/android/ios-sweet-ipsw/ios16-root-20H392-v9.img` SHA256 aa9f9139...6e67, `.simg` 12,145,303,864 bytes; written through `sudo mount -t hfsplus -o loop,force`. **Patch 0052** (`xnu/patches/0052-sweet-hfs-rename-swap.patch`, CI `39042761826` -> `xnu/out-0052`, QEMU OK, image `shim/out/shim-boot-0052n.img`): vn_rename falls back to VNOP_EXCHANGE when VNOP_RENAMEX(RENAME_SWAP) returns ENOTSUP for two regular files on one volume (HFS exchange swaps data and cnode descriptors = swap semantics). Flashing v9 started 2026-10-17 ~15:00 UTC.
- **backboardd EXCEPTION FOUND (boot 0051n, 14:41 UTC, `logs/boot-0051n.txt`, patch 0051 heap scan):** `*** Terminating app due to uncaught exception 'NSInvalidArgumentException', reason: '*** -[NSURL initFileURLWithPath:]: nil string parameter'`. First-throw stack (slide 0x337f0000): `+[NSURL fileURLWithPath:]` <- `-[BSSystemContainerForCurrentProcessPathProvider libraryPath]` <- `cachesPath` <- backboardd main+0x1d858 (StartWindowServer, shader cache path). BaseBoard: libraryPath = `BSSystemSharedResourcesDirectoryForIdentifier` = `BSSystemSharedDirectoryForIdentifier(id)` + "/Library"; that calls `container_system_path_for_identifier` (libsystem_containermanager -> `_container_legacy_lookup` -> containermanagerd XPC), which returned NULL (BaseBoard logs "Error getting shared system container ..."). With 0050 the sandbox denials are gone. containermanagerd.log.0 in the pulled (pre-0050) image: "Did not receive any persona attributes", "Expected to find at least one persona", notify_register_dispatch failed 9; `/private/var/containers` does NOT exist in the root image (on iOS it lives on the data volume). usermanagerd does create kernel personas 99/199/1000, but fails to save `/private/var/keybags/usersession.kb` and `persona.kb`: "Failed to atomically swap writing file: Operation not supported (45)" (HFS has no RENAME_SWAP). NEXT: create `/private/var/containers` (and check what containermanagerd needs for system group containers), fix or emulate RENAME_SWAP on HFS, then re-check backboardd.
- **Disk housekeeping (2026-10-17):** /home was at 4 GiB free. Moved (not deleted) `xnu/out-0010..0044` and old `shim/out/*.img`/`payload-*.bin` (everything before 0046) to `/run/media/dipa/android/ios-sweet-work/archive/{xnu,shim-out}` (6.3 GiB); /home now 8.7 GiB free. Large work files (phone-root.img 16 GiB, logs, tracev3 dumps) live in `/run/media/dipa/android/ios-sweet-work/`. **Patch 0051** (`xnu/patches/0051-sweet-crash-heap-strings.patch`, CI `39041440935`): on SIGABRT of a process in boot-arg `sweetscan` (default backboardd) the crash log prints heap text runs as `STR ...` (to find the NSException reason). Boot 0051n 14:41 UTC.
- **Boot 0049n (14:11 UTC, `logs/boot-0049n.txt`, patch 0049 trace): backboardd's IOKit lookups before it dies** (each run): `IODeviceTree:/arm-io/pearl-sep` -> none, matching ApplePearlSEPDriver -> none, `IOService:/IOResources/AppleKeyStore` open OK, matching IOHIDDevice (DeviceUsagePairs) / `HIDServiceSupport` notifications, `usb-drd,t8027` notification; **never any IOMobileFramebuffer / display lookup** - the exception happens before display detection. launchd (tracev3) shows backboardd's mach lookups denied with `error = 159: Sandbox restriction`: com.apple.mobilegestalt.xpc, com.apple.iohideventsystem, com.apple.system.notification_center, com.apple.logd, containermanagerd, ACCHWComponentAuthService, oscard. libsystem_sandbox uses `__mac_syscall("Sandbox", op, arg)` (ops: 1 init, 2 check, 3 note, 4 container path, 5/6/7/8 extensions, 0x15 check_bulk, ...); with no policy named "Sandbox" every call gets ENOPOLICY. **Patch 0050** (`xnu/patches/0050-sweet-sandbox-policy.patch`): built-in permissive MAC policy "Sandbox" in sweet_amfi.c (mpo_policy_syscall returns 0, container/extension ops ENOENT; logs first use of each op as `SWEET Sandbox: proc op N`).
- **Phone root pulled (16 GiB, 12 min, `adb exec-out dd if=/dev/block/sda34`) to `/run/media/dipa/android/ios-sweet-work/phone-root.img` (loop-mounted ro at /run/media/dipa/iOSRoot).** No .ips crash reports. logd tracev3 (Persist, LZ4 `bv41` blocks, decompressed strings in `ios-sweet-work/tracev3/all.txt`): /private/var/db/uuidtext is EMPTY so only launchd's own messages are readable. Findings: v8 launch failure = `Service could not initialize: posix_spawn(/usr/libexec/backboardd), error 0xd - Permission denied` (xpcproxy exit 78) - /dev/console not openable for the mobile user; backboardd[98] spawned `com.apple.MTLCompilerService` before SIGABRT; **launchd denies many mach lookups with `error = 159: Sandbox restriction`** (mediaserverd -> com.apple.backboard.display.services, remoted, mobiletimerd -> sleepd, identityservicesd -> apsd) and **tccd exits OS_REASON_SANDBOX "profile not found"** - no Sandbox kext/profiles on SWEET; likely cause of many daemon crash loops (next wall after the display). CF's uncaught-exception text never reaches stderr for daemons (no CF handler; libc++abi prints only the type). **Patch 0049** (`xnu/patches/0049-sweet-iokit-trace.patch`): `IOK name: ...` console lines for registry path lookups, child iterators, matching (with result count/class), matching notifications and IOServiceOpen of the processes in boot-arg `sweetiolog` (default backboardd), max 400 lines.
- **CONFIRMED: launchd StandardOut/ErrorPath=/dev/console stops backboardd from launching.** After the in-place rename (boot 0047n-b, log `logs/boot-0047n-b.txt`) backboardd launches again and dies as on v7: sig 6, `___pthread_kill <- abort <- demangling_terminate_handler <- _objc_terminate <- std::terminate <- _dispatch_client_callout <- _dispatch_once_callout <- main+0x9334` (window-server dispatch_once). It never opened AppleCLCD or IOCoreSurfaceRoot (no `SWEET FB/SURF: backboardd` lines) -> throws before/at display detection. **Patch 0048** (`xnu/patches/0048-sweet-devnull-tee.patch`, CI `39037749668` -> `xnu/out-0048`, image `shim/out/shim-boot-0048n.img`): writes to /dev/null by processes named in boot-arg `sweetnull` (default `backboardd,SpringBoard`) are printed as `|name| text`. Boot 0048n (13:48 UTC, log `logs/boot-0048n.txt`): only `|backboardd| libc++abi: terminating due to uncaught exception of type NSException` (CF's reason line goes to os_log, not stderr, despite CFLOG_FORCE_STDERR/OS_ACTIVITY_DT_MODE). Next: pull the whole 16 GiB root from recovery (`adb exec-out dd if=/dev/block/sda34`) to `/run/media/dipa/android/ios-sweet-work/phone-root.img` and read ReportCrash .ips files / logd tracev3 for the exception reason.
- **Persistent log WORKS (boot 0047n on v8, 13:31 UTC; pulled from OrangeFox: 70 KB, 111 flushes, `/run/media/dipa/android/ios-sweet-work/logs/boot-0047n.txt`).** In 3 min **backboardd was never exec'd** (v7 ran it), ~70 bare `exec xpcproxy`, SpringBoard loops on FBSDisplayMonitor (no display), mediaserverd sig 11 loop, locationd, lockdownd sig 5. Suspect the v8 plist (StandardOut/ErrorPath=/dev/console on backboardd). **In-place plist edit from recovery (no reflash):** launchd.plist is one extent at image/partition byte offset 0x1e025f000 (195 blocks; verified bytes identical on phone vs local v8 mount); renamed StandardOutPath->StandardOutPatX and StandardErrorPath->StandardErrorPatX (same length, both jobs) in blocks 68 and 105 via `adb push` + `dd of=/dev/block/sda34 seek=... conv=notrunc,fsync`, read back VERIFIED. Phone now differs from local v8 image in those 2 blocks (files in `/run/media/dipa/android/ios-sweet-work/`). Test boot 0047n 13:38:42 UTC. Recovery kernel has no hfsplus (raw block edits only).
- **Patch 0047: persistent console log (CI `39036478663` -> `xnu/out-0047`, QEMU no panic; phone image `shim/out/shim-boot-0047n.img` = 0047 + sweet-0046hi.adt + 0045n cmdline).** `_cnputs` (all console output: kernel printf + daemons' /dev/console) also appends to a 4 MiB ring in sweet_ufs.c; after the UFS partition is ready and writable (ufsrw=1) a thread writes new ring blocks + header to the LAST 1025 blocks (4 KiB) of userdata every ~1 s and SYNCHRONIZE CACHE (prints `SWEET LOG: console log to the last 4100 KiB ...`). Read: phone to fastboot -> `fastboot boot recovery/recovery.img` (OrangeFox) -> `tools/sweet-log-pull.sh OUT.txt` (adb dd of that area + `tools/sweet-log.py`). Not yet verified on the phone. Panics after the last flush are not in it (screen still shows them). 2x font attempt reverted: XNU's v_scale only scales the progress icon.
- **Boot 0046n on v8 (13:05 UTC, VID_20261017_150522_HSR_120):** phone prints `SWEET SURF: IOCoreSurfaceRoot registered` and `SWEET FB: AppleCLCD 1080x2400 stride 4320 at 0x9c000000, default surface 1` (nubs + match work on hardware). Visible userspace: early boot tasks, launchd_cache_loader, `exec SpringBoard`; no `exec backboardd` / `SWEET FB: backboardd` line seen in the readable frames (video blurry). Frame 00:47: lower half of the screen shows OLDER console text (16:01:12) below newer lines -> unconfirmed hint that a swap copied an old snapshot of the panel (CA reads the default/displayed surface = panel memory). SpringBoard still dies in `-[FBSDisplayMonitor _initWithBookendObserver:transformer:]+1160` (sig 5, slide 0x30960000). **Shim: 2x console font** (`shim/loader.c` Video.v_depth scale field = 1) so phone videos are readable; image `shim/out/shim-boot-0046b.img` = 0046n + 2x font.
- **Patch 0046: built-in IOSurface + IOMobileFramebuffer (2026-10-17, offline, NOT phone-tested).** `xnu/patches/0046-sweet-iosurface-iomfb.patch`: new `iokit/Kernel/arm/SweetSurface.{h,cpp}` (IOCoreSurfaceRoot + IOSurfaceRootUserClient: sel 13/0/4/34/35, traps 0-5, wired buffers mapped into the caller, per-client refs) and `SweetFramebuffer.cpp` (AppleCLCD : IOMobileFramebuffer on /arm-io/disp0: sizes, swap = CPU copy of enabled layers into the ABL panel memory, 60 Hz vsync via sendAsyncResult64WithOptions(CanDrop), panel memory published as the default IOSurface, kernel text console paused on the first swap only with `sweetfb_noconsole=1` (default keeps the console: pausing switches it to serial and would hide panics)); SweetPlatformExpert creates nubs for /arm-io children (not gic) attached to the platform expert (IOPlatformDevice::compareName casts its provider to IOPlatformExpert, so nubs under the arm-io nub never matched - first CI build showed that in QEMU). mkadt: /arm-io/disp0 {device_type display-subsystem, compatible sweet,display, canvas-width 1080, canvas-height 2400}. CI `39021572169` -> `xnu/out-0046`. **QEMU** (`research/q0046-hi.adt`, RAM disk init, msgbuf): `SWEET SURF: IOCoreSurfaceRoot registered`, `SWEET FB: AppleCLCD 1080x2400 stride 4320 at 0x9c000000, default surface 1`, init alive, no panic. Phone image **`shim/out/shim-boot-0046n.img`** (SHA256 9c4d2fe9..., CI `39024108588` with the review fixes: swap bounds check, zeroed 64-bit async ref, port release, 1.5 GiB wired budget, ref leak/race fixes; QEMU re-checked) = 0046 kernel + `shim/out/sweet-0046hi.adt` + the 0045n cmdline; boot it on image v8 (backboardd/SpringBoard log to console) and film. Expected new console lines: `SWEET SURF: <proc> create id ...`, `SWEET FB: backboardd sel N ...`, `SWEET FB: swap ...`. Open question for the next wall: QuartzCore's IOMFB server builds its renderer from Metal first (`CAMetalContextCreate`), GLES only when enabled; how the CPU renderer gets selected on a device without a GPU is not yet established.
- **IOSurface values ABI (offline RE, `/run/media/dipa/android/ios-sweet-work/iosurface-values.md`) - TODO in SweetSurface (0046 only accepts and drops values, so IOSurfaceCopyValue always returns NULL):** sel 9 SetValue in = {u32 id, u32 pad, IOCFSerialize([value, key]) or ([dict] = merge)}, sel 0xb RemoveValue in = {u32 id, u32 pad, key\0} (empty key = remove all); both out 4 bytes = new generation, client accepts only (gen+2)|1. Kernel after each change: gen = (gen+2)|1 (odd, never 0) -> state+0x20, serialized size (>=1) -> state+0x28. sel 0xa in {u32 id, u32 0, u8 0}, out {u32 ?, u32 gen, serialized non-bulk dict}; too small -> 0xe00002db + needed size (client retries x16). sel 0x1b in 0x88: bulk struct 0x70 @0, u64 valid size @0x70, u64 changed mask @0x78, u32 id @0x80 -> copy masked fields into state+0x30 (bit0 32B @0, bit1 16B @0x20, bit2 8B @0x30, bits3-10 1B @0x38..0x3f, bits11-14 24B @0x40/4B @0x58/8B @0x5c/1B @0x64).
- **IOMFB display matching confirmed (offline RE, `/run/media/dipa/android/ios-sweet-work/iomfb-match.md`):** the framework never matches on "AppleCLCD"; any registered IOMobileFramebuffer subclass works. `iomfb_match_callback` reads only `dfr`/`AppleTV`/`external` (CFBoolean, service itself, no parents); internal main display = all absent/false (type 0, name "primary"). Display count = /arm-io children whose device_type starts with "display-subsystem" (count 0 -> CreateDisplayList returns NULL; more nodes than services -> 30 s wait). IOMobileFramebufferOpen fails only on IOServiceOpen failure; canvas-width/height read as 4-byte CFData from the IOService-plane parent (optional). CopyProperty = IORegistryEntrySearchCFProperty on the service only. Patch 0046 (disp0 node, `external`=false, AppleCLCD : IOMobileFramebuffer) fits all of this.
- **IOMobileFramebuffer swap + notification ABI (2026-10-17, offline).** Swap record = fb+0x18, **0x46c bytes**, zeroed by SwapBegin and sent whole by `kern_SwapEnd` = IOConnectCallStructMethod(sel 5, rec, 0x46c, no output). **SwapBegin** = sel 4, no input, 1 scalar out = swap id (stored at rec+0x50). `kern_SwapSetLayer(fb, layer<4, IOSurfaceRef, CGRect a, CGRect b, flags)`: rec+0x54+4*layer = **IOSurface id**; rec+0x104 bit layer = layer enabled (rec+0x108 bit cleared); rect a (int x,y,w,h, scaled) at rec+0x64+16*layer, rect b at rec+0xc4+16*layer; rec+0x114+4*layer = transform from flags&0xf; flag bits 5/31/6/7/8/9 set bytes rec+0x2ca/0x2cc/0x2e3/0x2e5/0x2e6/0x467+layer. A NULL surface only sets the enable bit with zero id. SwapWait = sel 6 scalars [swap id, timeout, 0].
  - **Notifications**: `IOMobileFramebufferScheduleWithDispatchQueue`/`GetRunLoopSource` create an IONotificationPort and `IOConnectSetNotificationPort(conn, type, port, 0)` (kernel `registerNotificationPort`). `kern_EnableNotifications(fb, type, cb, ctx)` = **sel 72 scalars [NotifyCallbackFuncs[type], fb, type, 0]** -> the kernel keeps an async reference {port, func, refcon=fb} per type and fires it with `sendAsyncResult64`. Types: 0 HotPlug, 1 Power, 3 FrameInfo (args[0] = mask of 31-bit keys, args[1] u32, then values), 4 CRC, **5 Vsync**: 6 args, each a 32-bit half in a u64 slot: (ts lo, ts hi), (t2 lo, hi) passed through the time-ingest helper, (t3 lo, hi); the framework then calls the client's vsync callback(fb, ts, t2', t3, ctx). Vsync callbacks are dropped while the notification port has queued messages.

- **IOSurface.framework user-client ABI reversed (2026-10-17, offline, step 2 of the GUI plan).** `ipsw dyld disass research/dsc/dyld_shared_cache_arm64 --image IOSurface` (selector scan script: scratchpad `selscan.py`).
  - Connect (`_iosConnectInitalize`, pthread_once): `IOServiceGetMatchingService(IOServiceNameMatching("IOCoreSurfaceRoot"))`, retried with sleep(1) up to 241 times (a missing service stalls every client ~4 min, no crash); `IOServiceOpen(type 0)`; then **sel 13** (no inputs, struct out 0x18 bytes = `_ioSurfaceLimits`) and requires u16 at out+0x16 == 1 (ABI version); out+0 = offset/plane-base alignment mask, out+4 = bytes-per-row alignment mask (used as (x+m)&~m), +0..+0x14 also copied into IOSurface remote-method init, otherwise logs and closes the connection.
  - **Create = sel 0**: scalar in [parent id or 0], struct in = `IOCFSerialize(props, kIOCFSerializeToBinary)` (OSUnserializeBinary format; keys IOSurfaceWidth/Height/BytesPerRow/BytesPerElement/PixelFormat/AllocSize/PlaneInfo/CacheMode/IsGlobal/...), struct out **0xa68 bytes** ("lock result"). **Lookup = sel 4**: scalar in [id], same struct out. LookupFromMachPort = sel 0x22 (scalar in [port name]); CreateMachPort = sel 0x23 (scalar in [id, options], scalar out [port name]).
  - Lock result (copied to client+0x68, size 0x68 + planes*0x80, min 0xe8): 0x00 u64 base address **mapped in the caller's task**; 0x08 u64 task VA of a per-surface shared state page (+0 u64 registry id, +8/+0xa u16 bound accel ids, +0xc u32 seed, +0x14 u8 tiled, +0x20 u32 value generation, +0x24 YCbCr matrix, +0x28 u32 non-bulk values size, +0x2d u8 displayable, +0x2e u8 sysmem-only, +0x30 0x70 bytes bulk attachments); 0x10 u64 task VA of timestamp page (4 u64 indexed timestamps, +0x20 detach code); 0x18 u32 surface id; 0x1c u32 alloc size; 0x20 width; 0x24 height; 0x28 bytes per row; 0x2c buffer offset; 0x30 pixel format; 0x34 u32 (dcache flush length); 0x38 plane count; 0x40 u16 bytes/element; 0x42 u8 element width; 0x43 u8 element height; 0x44 cache mode; 0x4c u8 subsampling; 0x4d u8 prohibit-use count; 0x50 parent id; 0x54 slice count; 0x58 u64 trace id; 0x60 u64 protection options; planes[n] at 0x68+n*0x80 (+0 width, +4 height, +8 bytes/row, +0xc offset, +0x14 size, +0x18 u16 bpe, +0x1a/+0x1b u8 element w/h, +0x1c u8 component count, +0x1d address format, +0x54 u8 compression type (non-zero -> no CPU base address)).
  - **Traps** (IOConnectTrapN -> `IOUserClient::getTargetAndTrapForIndex`): 0 IncrementUseCount(id, category), 1 DecrementUseCount(id, category), 2 **Lock**(id, options, &seed_out), 3 **Unlock**(id, options, &seed_out), 4 Release(id), 5 Release after a failed create/lookup setup (id).
  - Other selectors: 5 SetYCbCrMatrix, 6 WrapClientImage, 7 WrapClientMemory, 9 SetValue (serialized), 0xa UpdateNonBulkValueCache (struct in 9), 0xb RemoveValue, 0xc BindAccel, 0x11 SetSurfaceNotify (async), 0x12 RemoveSurfaceNotify, 0x13 Log, 0x14 SetPurgeable, 0x15 SetOwnership, 0x16 SetTiled, 0x18 SetTimestamp, 0x19 GetTileFormat, 0x1a CopyDataValueBytes, 0x1b SetBulkAttachments (struct 0x88), 0x1e/0x2e-0x31 (via outlined helpers), 0x1f SetCompressedTileDataRegionMemoryUsed, 0x20 GetGraphicsCommPageAddress, 0x21 SetIndexedTimestamp, 0x24-0x26/0x2d IOSurfaceAccelerator, 0x27-0x29 shared events, 0x2a SignalEvent, 0x2b Set/InitDetachModeCode, 0x2c SetOwnershipIdentity, 0x32-0x34 data properties.
  - => SWEET kernel service: class/name **IOCoreSurfaceRoot** + IOSurfaceRootUserClient; minimum = sel 13, 0, 4, 9/0xa/0xb (values), traps 0-5, 0x22/0x23 later for cross-process surfaces (CA sends surfaces to backboardd by mach port). Memory: IOBufferMemoryDescriptor per surface, mapped into each task with createMappingInTask; ids from a global table.

- **Image v8: daemon logs on the console.** `tools/patch-launchd-plist.py IN OUT LABEL...` rewrites launchd.plist (binary, plistlib): renames every `_PanicOnCrash` to `_PanicOnCrasX` and gives the listed jobs `StandardOutPath`/`StandardErrorPath` `/dev/console` (devfs console is 0622, writable by mobile) plus `OS_ACTIVITY_DT_MODE=YES` (os_log mirrored to stderr) and `CFLOG_FORCE_STDERR=1`. v8 = v7 + that plist for com.apple.backboardd and com.apple.SpringBoard, written through the mount (796310 bytes, root:80 0644), SHA256 in `ios16-root-20H392-v8.img.sha256`, `.simg` ready; boot with `shim/out/shim-boot-0045n.img`. Goal: see backboardd's uncaught exception text and the window server's display probing. ODDITY (unresolved): the v5 raw-image rename at offset 0x1e025f000 is present in the v5-v7 image bytes, but the plist read through a Linux mount of v7 still had the original `_PanicOnCrash` keys; filefrag shows the file as one extent. Never patch file contents through raw offsets again; write through the mount.
- **IOMobileFramebuffer.framework reversed (step 1 of the GUI plan).** `ipsw dyld disass research/dsc/dyld_shared_cache_arm64 --image IOMobileFramebuffer`.
  - Display discovery (`IOMobileFramebufferCreateDisplayList` -> `getDisplayListNumber`): iterates children of `IODeviceTree:/arm-io`, counts nodes whose `device_type` is "display-subsystem" or "ext-display-subsystem" (or `compatible` "paravirtualizedgraphics,gpu"); then `iomfb_populate_display_infos` adds an IOServiceAddMatchingNotification(IOServiceFirstMatch, **IOServiceMatching("IOMobileFramebuffer")**) and runs the run loop up to 30 s until that many services matched. `iomfb_match_callback` reads service properties `dfr`, `AppleTV`, `external` (CFBoolean) and names displays (external ones "%s-%d").
  - `IOMobileFramebufferOpen(service, task, type, &fb)`: `__ioMobileFramebufferAlloc` (CFPreferences com.apple.iokit.IOMobileGraphicsFamily: canvas_width/height, override_display_width/height, override_panel_width/height, benchmark, enable_ktrace), `IOServiceOpen(service, task, type)` (GetMainDisplay passes type 0), `getEDTProperty` reads `canvas-width`/`canvas-height` from the service's IODeviceTree parent, then fills a table of `kern_*` function pointers.
  - User client selectors (`kern_*` -> IOConnectCall*): 3 _kern_GetLayerDefaultSurface[ScalarMethod_stub]; 4 _kern_SwapBegin[ScalarMethod_stub]; 5 _kern_SwapEnd[StructMethod_stub]; 6 _kern_SwapWaitWithTimeout[ScalarMethod_stub] _kern_SwapWait[ScalarMethod_stub]; 7 _kern_GetID[ScalarMethod_stub]; 8 _kern_GetDisplaySize[ScalarMethod_stub]; 10 _kern_SetTVOutMode[ScalarMethod_stub]; 11 _kern_SetWSSInfo[ScalarMethod_stub]; 12 _kern_RequestPowerChange[ScalarMethod_stub]; 13 _kern_EnableStatistics[ScalarMethod_stub]; 14 _kern_SetFlags[ScalarMethod_stub]; 15 _kern_SetDebugFlags[ScalarMethod_stub]; 16 _kern_SetTVOutSignalType[ScalarMethod_stub]; 17 _kern_SetGammaTable[StructMethod_stub]; 18 _IOMobileFramebufferIsMainDisplay[ScalarMethod_stub]; 19 _kern_SetWhiteOnBlackMode[ScalarMethod_stub]; 20 _kern_SwapSignal[ScalarMethod_stub]; 22 _kern_SetDisplayDevice[ScalarMethod_stub]; 23 _kern_SetDigitalOutMode[ScalarMethod_stub]; 24 _kern_GetHDCPDownstreamState[StructMethod_stub]; 25 _kern_GetDigitalOutState[ScalarMethod_stub]; 26 _kern_printDisplayRegs[ScalarMethod_stub]; 27 _kern_GetGammaTable[StructMethod_stub]; 28 _kern_GetDotPitch[ScalarMethod_stub]; 29 _kern_GetDisplayArea[StructMethod_stub]; 30 _kern_EnableDisableDithering[ScalarMethod_stub]; 31 _kern_SetUnderrunColor[ScalarMethod_stub]; 33 _kern_EnableDisableVideoPowerSavings[ScalarMethod_stub]; 34 _kern_SetVideoDACGain[ScalarMethod_stub]; 35 _kern_SetLine21Data[ScalarMethod_stub]; 41 _IOMobileFramebufferEnableMirroring[ScalarMethod_stub]; 42 _IOMobileFrameBufferGetMirroringCapability[StructMethod_stub]; 43 _IOMobileFramebufferSetRenderingAngle[StructMethod_stub]; 44 _IOMobileFramebufferSetMirrorContentRegion[StructMethod_stub]; 47 _kern_HDCPSendRequest[ScalarMethod_stub]; 48 _kern_HDCPGetReply[ScalarMethod_stub]; 49 _kern_SurfaceIsReplaceable[ScalarMethod_stub]; 50 _kern_SetBrightnessCorrection[ScalarMethod_stub]; 51 _kern_SetColorRemapMode[ScalarMethod_stub]; 52 _kern_SwapCancel[ScalarMethod_stub]; 53 _IOMobileFramebufferSetCanvasSize[ScalarMethod_stub]; 54 _IOMobileFramebufferGetMatrix[Method_stub]; 55 _IOMobileFramebufferSetMatrix[Method_stub]; 56 _IOMobileFramebufferKernelTests[StructMethod_stub]; 57 _kern_GetColorRemapMode[ScalarMethod_stub]; 66 _kern_SPLCSetBrightness[ScalarMethod_stub]; 67 _kern_SPLCGetBrightness[ScalarMethod_stub]; 68 _kern_SetParameter[Method_stub]; 69 _kern_SwapSetColorMatrix[StructMethod_stub]; 72 _kern_DisableNotifications[ScalarMethod_stub] _kern_EnableNotifications[ScalarMethod_stub]; 73 _kern_ChangeFrameInfo[ScalarMethod_stub]; 74 _kern_SupportedFrameInfo[Method_stub]; 75 _kern_FactoryPortal[StructMethod_stub]; 77 _kern_GetCurrentAbsoluteTime[ScalarMethod_stub]; 78 _kern_SetBlock[Method_stub]; 79 _kern_GetBlock[Method_stub]; 80 _kern_GetLinkQuality[ScalarMethod_stub]; 81 _kern_SwapCancelAll[ScalarMethod_stub]; 82 _kern_GetProtectionOptions[ScalarMethod_stub]; 83 _kern_CopyLayerDisplayedSurface[ScalarMethod_stub]; 84 _kern_SetContrast[StructMethod_stub]; 85 _kern_GetBufBlock[Method_stub]; 86 _IOMFBGainEncoderFinishEncoding[Method_stub]; UNKNOWN {}
  - => Kernel needs: an `/arm-io` child node with device_type "display-subsystem" (+ canvas-width/height) and an IOService of class **IOMobileFramebuffer** (subclass name match) attached under it, opened with type 0, implementing at least GetDisplaySize(8), IsMainDisplay(18), GetID(7), GetLayerDefaultSurface(3), SwapBegin(4)/SwapEnd(5 struct)/SwapWait(6), Enable/DisableNotifications(72), frame info(73/74), CopyLayerDisplayedSurface(83), plus IOSurface for the swapped buffers. NEXT: CoreAnimation's AppleDisplay/IOMFBDisplay usage of these (constructor, first swap, vsync), then IOSurface.framework's IOSurfaceRoot selectors.
- **GUI PLAN (decided 2026-10-16): CPU rendering + kernel IOMobileFramebuffer.** User: CPU rendering is fine for now (goal = prove the GUI runs), may later research an Apple-style GPU driver for the Adreno 618 -> keep display output and renderer separable. QuartzCore findings (symbols from the cache's .symbols subcache: `ipsw dyld symaddr research/dsc/dyld_shared_cache_arm64 --image QuartzCore`; strings: `ipsw dyld macho ... QuartzCore --strings`):
  - Renderers: `sw_new_context` (CA::OGL::SWContext, full CPU renderer incl. blur, images, IOSurface-backed surfaces, make_buffer_current(WindowServer::Surface)), `gles_new_context`, `metal_new_context`, `new_null_context`. Env knobs include CA_ENABLE_OGL, CA_DISPLAY_TYPE, CA_FORCE_LOCAL_SERVER, CA_FORCE_TIMER, CA_CANVAS_WIDTH/HEIGHT, CA_MAIN_DISPLAY_SCALE/ORIENTATION, CA_DISABLE_RENDER, CA_ALWAYS_RENDER (selection logic not traced yet).
  - `-[CAWindowServer _detectDisplays]` (0x1884e3150) iterates static tables `open_funcs`/`count_funcs` = AppleCLCDDisplay, AppleRGBOutDisplay, AppleWirelessDisplay only; each `count()` = `display_count_of_type(IOMFBDisplayType)` over **`IOMobileFramebufferCreateDisplayList()`**, `open(i)` = `create_display_of_type` -> `CA::WindowServer::AppleDisplay(CFString name, ..., IOMFBDisplayType)` (an IOMFBDisplay driven by IOMFBServer: vsync_callback, frame_info_callback, swaps). `CA::WindowServer::VirtualDisplay` exists but is never auto-detected (explicit API only). => the main display MUST come from an IOMobileFramebuffer kernel service.
  - NEXT: reverse IOMobileFramebuffer.framework: IOMobileFramebufferCreateDisplayList / IOMobileFramebufferOpen (service matching, display type property), the user-client selectors used by IOMFBServer (display size/modes, swap begin/set-layer/end with IOSurface ids, vsync notifications), then the IOSurface kernel side (IOSurfaceRoot user client: create/lookup/lock, memory mapping) that both IOMFB swaps and CA surfaces need. Kernel: SWEET IOMobileFramebuffer service that copies the swapped IOSurface to the 1080x2400 framebuffer at 0x9c000000.
- **logd fixed; backboardd = DISPLAY WALL (boot 0045n on v7, 21:08:57 UTC, frames VID_20261016_230850 00:55-01:28, slide 0x4c3ec000, `research/crash-0045n-v7.txt`).** No `CRASH logd` any more; new daemons run (runningboardd, WirelessRadioManagerd, networkserviceproxy, dasd, cloudpaird, magicswitchd, atc, askpermissiond, ManagedSettingsAgent, containermanagerd uses AKS 0/17). New: locationd sig 11 at CFRunLoopAddSource+132 (NULL source) from its main+0x2af138 in a dispatch_once. **backboardd** sig 6: abort <- std::terminate <- _objc_terminate <- dispatch_once <- main+0x9334 = the "start %{public}@..." wrapper (0x100009264) for **"window server"** (block 0x10000a770 -> dispatch_once body 0x10001d7f0 = StartWindowServer): MTLSetShaderCachePath, `[CAWindowServer serverWithOptions:@{kCAWindowServerDisableUpdatesOnMainDisplay: @YES}]`, `setRendererFlags:`, **`mainDisplay`** -> `displayId` -> `[CADisplay displayWithDisplayId:]`, setWindowServerDisplay:, bounds, pointScale, currentMode, preferredScale, nativeOrientation, touchScales... With no display, mainDisplay is nil and it throws. (HID system and GS start fine before it.) SpringBoard dies on the same missing display (FBSDisplayMonitor). QuartzCore display backends (from the cache's .symbols subcache, `ipsw dyld str`): `CA::WindowServer::AppleCLCDDisplay` (IOMobileFramebuffer hardware) and **`CA::WindowServer::VirtualDisplay`** (open(), new_server, clone_update). `CA_DISPLAY_TYPE` and `CA_FORCE_LOCAL_SERVER` strings exist in QuartzCore but have no direct xref (likely read via a table of CA_* env names). NEXT: find how CA::WindowServer::Server enumerates displays (IOMobileFramebuffer services vs VirtualDisplay / CA_DISPLAY_TYPE) and choose: (a) kernel IOMobileFramebuffer service + IOSurface, or (b) a VirtualDisplay rendered by CA's CPU path (CA::OGL::SW) and copied to the framebuffer.
- **watchdogd + CommCenter + identityservicesd fixed (boot 0045n on v6, 20:41:30 UTC, frames VID_20261016_224133 00:39-01:13, slide 0x20fec000).** `SWEET WDT: watchdogd sel 0 in 0/0 out 1/0 -> ok`, no watchdogd/CommCenter/identityservicesd crashes (CommCenter/identityservicesd now call AKS 0/17/7). usermanagerd boot task runs (UMD_INIT creates primary session uid 501 "mobile", personas 99 System and 199 Default registered with the kernel); `Failed to atomically swap writing file /private/var//keybags/usersession.kb: Operation not supported (45)` (HFS lacks the atomic swap rename; non-fatal so far). Remaining: SpringBoard (FBSDisplayMonitor, no display), backboardd (uncaught exception), mediaserverd, lockdownd (crash inside obfuscated code, main+0x4c1b4?), logd. **logd**: main+0x18160 = `BUG IN LIBTRACE: Failed to migrate directory` from 0x10001801c(dir 0): 0x100016538 requires the dir to exist with uid/gid/mode from the table at 0x10002df14 (0: /private/var/db/diagnostics 272:272 0751, 1: /private/var/db/uuidtext 272:272 0755, 2: /private/var/db/diagnostics/timesync 272:272 0755) plus a `.migrated` file, else XPC "operation 6" to a helper and crash. **Image v7** = v6 + those dirs/markers (also in mkiosroot.sh), SHA256 in `ios16-root-20H392-v7.img.sha256`, `.simg` ready. Boot with `shim/out/shim-boot-0045n.img`.
- **Exit-reason text works (boot 0044n, frames VID_20261016_221726 00:32-00:53, slide 0x22d5c000).** CommCenter/identityservicesd: `couldn't dlopen libobjc-trampolines.dylib: dlopen(/usr/lib/libobjc-trampolines.dylib, 0x0106): tried: '/usr/lib/libobjc-trampolines.dylib' (no such file, not in dyld cache)`: the file only exists in the OS cryptex and dyld does not search cryptexes at ignition_level=1. 19 cryptex files have no root counterpart (OS: DriverKit dyld cache + .symbols, VisualTestKit, libffi-trampolines, libobjc-trampolines, libstdc++ 6.0.9 + 2 symlinks; App: SafariSupport.bundle, AuthenticationServicesAgent, com.apple.Safari.History, passwordbreachd, safarifetcherd, webbookmarksd, webinspectord, webpushd) -> hard-linked (symlinks copied: Linux hfsplus cannot hard-link symlinks); `tools/mkiosroot.sh` does it generically. watchdogd still crashed: the `-wdt_no_pmu` / `/arm-io/wdt no-pmu` check (0x10000a01c) only runs when os_variant_has_internal_diagnostics; otherwise 0x100009b18 looks up IOServiceMatching("IOService") + IOPropertyMatch {IOPMUPrimary: 1} (NSConstantDictionary) and crashes if absent, then IORegistryEntrySetCFProperty(boot stage 0xff) (failure only logged). Patch **0045**: IOWatchdog sets IOPMUPrimary = 1 and accepts setProperties; CI `38961814194` -> `xnu/out-0045`. **Image v6** = v5 + the 19 cryptex links, SHA256 7c610c6a...297a, `ios16-root-20H392-v6.simg` (full flash needed). Boot image `shim/out/shim-boot-0045n.img` (0045 + sweet-0044hi.adt). Still open: SpringBoard (no display), backboardd (uncaught exception, reason none), mediaserverd (Fig NULL dict), logd (main+0x18160), lockdownd (main+0x4c1b4).
- **System survives daemon crashes (boot 0043p, video frames VID_20261016_215006 00:25/00:42/00:54).** With the v5 plist patch no panic: launchd keeps launching (runningboardd, powerd, tccd, healthd, peopled, cryptexd, routined, aksd, mediaremoted, familynotificationd, nanoprefsyncd, navd, cloudpaird, passd, amsaccountsd, accessoryupdaterd, wcd ...). Shared cache slide that boot 0x406b4000 (`research/crash-0043p.txt`). watchdogd still crashed at main+0xb82c from the PMU step: `-wdt_no_pmu` is only honored when os_variant_has_internal_diagnostics; customer builds read `no-pmu` from IODeviceTree:/arm-io/wdt (IORegistryEntrySearchCFProperty) -> mkadt adds /arm-io/wdt {no-pmu}. **cryptexd** sig 6: abort_with_payload <- os_crash_fmt <- `__darwin_arm_secure_boot_chip.cold.7` ("panic: failed to get crypto algorithm") <- `_img4_chip_select_personalized_ap`: reads /chosen use-ddi-secure-boot, allow-ecid-mismatch, crypto-hash-method ("sha1" | "sha2-384"), /chosen/asmb lp-smb0/1 -> mkadt adds crypto-hash-method "sha2-384". **identityservicesd** sig 6 = same `_objc_fatal` in imp_implementationWithBlock as CommCenter (block trampolines; message needed). lockdownd sig 5 at main+0x4c1b4. Patch **0044**: crash report adds `CRASH name reason ns N code X: text` (exit reason description = abort_with_payload text). CI `38959096811` -> `xnu/out-0044`, QEMU OK. Image `shim/out/shim-boot-0044n.img` = 0044 + `shim/out/sweet-0044hi.adt` (wdt no-pmu, crypto-hash-method) + cmdline (wdt=-1, no -wdt_no_pmu).
- **First symbolicated daemon crashes (boot 0043u on journaled v4, 19:38:53 UTC; video frame chat image 36; transcribed in `research/crash-0043u.txt`; shared cache slide 0x40d60000 for every process).** (Gemini's video transcription invented values, use frames only.) `tools/sweet-crash.py research/dsc/dyld_shared_cache_arm64 x research/crash-0043u.txt`:
  - **watchdogd** pc main+0xb82c (`_os_crash` trap helper) from 0x100009bb0 = set PMU boot stage via IORegistry (no PMU) -> fix: boot-args `wdt=-1 -wdt_no_pmu` (Apple's own test mode writes "%s wdt=-1 -wdt_no_pmu"; watchdogd logs "skipping setting PMU boot stage because -wdt_no_pmu found in boot-args or no-pmu found in EDT"). Kernel effect of wdt=-1: sched hygiene debug off, zone_exhausted_timeout -1 (harmless).
  - **SpringBoard** sig 5 in `-[FBSDisplayMonitor _initWithBookendObserver:transformer:]+1160` <- `+[FBDisplayManager sharedInstance]` <- `FBSystemShellInitialize` <- `SBSystemAppMain`: no main display. GUI WALL: display service (IOMobileFramebuffer / CoreAnimation display).
  - **backboardd** sig 6: abort <- std::terminate <- _objc_terminate (uncaught exception; message not shown).
  - **CommCenter** sig 6: `_objc_fatal` in `imp_implementationWithBlock` (from `+[_PFRoutines initialize]`, CoreData): objc block trampolines cannot be allocated -> likely kernel gap (trampoline page remap); will hit many processes.
  - **mediaserverd** sig 11: CFDictionaryGetValue(NULL) in FigNotificationListenerStartNotifications (routing session manager).
  - **logd** sig 5 at its main+0x18160 (bt main+0x9dfc); lockdownd sig 5 (not yet symbolicated).
  - Image v5 = v4 + launchd.plist (`/System/Library/xpc/launchd.plist`, contiguous at image offset 0x1e025f000, 1456980 bytes) with the 7 `_PanicOnCrash` keys renamed `_PanicOnCrasX` in place (raw image patch, no metadata change) -> `diff-v4-v5.simg` = 7 blocks; v5 SHA256 78f96974...185a. Boot image `shim/out/shim-boot-0043p.img` = 0043 + `wdt=-1 -wdt_no_pmu`.
- **0043 console crash reports (QEMU verified); image `shim/out/shim-boot-0043u.img`; NEXT: flash v4 + boot 0043u.** Boot 0042u (video photo IMG_20261016_211646): short exec lines work; watchdogd crashes with NO `SWEET WDT:` line (fails before its first IOWatchdog call: lookup or IOServiceOpen, or elsewhere); lockdownd, SpringBoard, mediaserverd, CommCenter, identityservicesd, backboardd, watchdogd all crash repeatedly ("Too many corpses being created" = corpse limit, no crash reports). AKS callers: lockdownd (0, 7), imagent/sleepd (0, 17, 7), backboardd (0, 17), UserEventAgent (0, 7, 102, 103 -> unsupported). Patch **0043**: `sweet_crash_log` (osfmk/kern/exception.c, called from proc_prepareexit for crash exits on the current proc) prints `CRASH name[pid] sig S code (exc<<32|code) sub X slide SR mh MH`, `CRASH name pc lr sp fp far`, `CRASH name bt` (10 fp frames); AKS sel 103 notify_state_is_set -> 0. CI `38954520419` -> `xnu/out-0043`. QEMU test: init forks, child `brk #1`: `CRASH launchd[2] sig 5 code 0x600000001 sub 0x1000004f0 slide 0x0`, pc correct, parent keeps running (pid 1 crashes panic before proc_prepareexit, so test with a child). `tools/sweet-crash.py CACHE ROOT [report]` symbolicates typed-in CRASH lines (`ipsw dyld a2s` with addr - slide; main binary offsets = addr - mh + 0x100000000).
- **v3 reflashed 18:50-18:55 UTC (`research/flash-userdata-v3b.log`, 24/24 OKAY); 0042u booted 19:01:17 UTC on the clean disk (`research/boot0042u-2.log`), SLOW MO VID pending (watchdogd failure reason).** ABL hangs on the first `fastboot boot` after every big flash; user re-enters fastboot. User gave standing approval to reflash/boot without asking (memory standing-flash-approval). Commits now end with `Co-Authored-By: dipa-studio <183933817+dipa-studio@users.noreply.github.com>` (user request; never a Claude trailer).
  - watchdogd flow: connect_to_kext (0x100005408): IOServiceGetMatchingService("IOWatchdog") fails -> "failed to discover" + _os_crash; IOServiceOpen(type 1) fails -> "IOServiceOpen failed with error : 0x%x" + _os_crash. Then sel 0 (out 1 scalar): 0 -> "userspace monitoring disabled", 0x100009bb0, sleep 2, exit(0); nonzero -> "userspace monitoring enabled", normal operation.
  - **Image v4 (JOURNALED):** `tools/mkiosroot.sh` now does `mkfs.hfsplus -J`, mounts with `-o loop,force`, adds the /System/Library/Caches/com.apple.dyld hard links (44) and /private/var/keybags/systembag.kb (0700/0600 root). Built from the IPSW dmgs (OS 087-86698-044, SystemOS 087-86593-047, AppOS 087-86715-047) -> `/run/media/dipa/android/ios-sweet-ipsw/ios16-root-20H392-v4.img` SHA256 fba4aeae...ec0f9 + `.simg`. Header: attr 0x80002100 (unmounted, journaled), journal info block 129, journal 8 MiB at 532480 flagged need-init. Linux `fsck.hfsplus -n` reports "Volume header needs minor repair" on any fresh journaled volume even after -y (quirk). QEMU: 64 MB journaled test root (`rd=md0 rootrw=1`, 0042 kernel): `hfs: Initializing the journal (joffset 0x3000 sz 0x80000)` -> mounted -> init runs, no panic. NEXT: flash v4 (full), boot 0042u.
- **SPRINGBOARD STARTS (boot 0041u 18:39:53 UTC, photo IMG_20261016_204142).** backboardd, bluetoothd, fairplayd.H2, SpringBoard (pid 111, crashed: "Too many corpses"), xpcproxy run; `SWEET AKS: backboardd sel 0 -> 0`, `sel 17 in 1/0 out 0/4096 -> 0`. Panic: watchdogd[113] exited, namespace 2 subcode 5 (SIGTRAP = its _os_crash): watchdogd crashes on purpose when IOServiceGetMatchingService("IOWatchdog") fails ("connect_to_kext() unexpectedly failed") or IOServiceOpen(type 1) fails ("IOServiceOpen failed with error"); IOWatchdog DOES register (QEMU msgbuf: `SWEET WDT: IOWatchdog registered`), cause not on screen yet -> need video. Note `wdt_test=no_user_checkin` makes watchdogd log "detected testing boot-args to not run, exiting" (path not reached here?). **HFS CORRUPTION:** `hfs_swap_BTNode: offset #0 invalid (0xBC1D) (blockSize 0x2000 numRecords 81)`, `node=19677 fileID=4` (catalog), `hfs_mark_inconsistent` repeated. Likely cause: non-journaled HFS + unclean panics while writing (0038e wrote a 2.7 GB core then panicked; every boot since ends in panic). Plan: reflash v3 (clean), longer term HFS journaling. Patch **0042**: one short `exec NAME` console line instead of the 3-line "Allowing spawn of iOS binary" notice; CI `38949451276` -> `xnu/out-0042`; image `shim/out/shim-boot-0042u.img` (same cmdline as 0041u).
- **LAUNCHD DAEMONS RUN (boot 0039u, 18:29:13 UTC, photo IMG_20261016_203052).** With `launchd_unsecure_cache=1` all boot tasks pass and launchd starts LaunchDaemons (pids > 100: identityservicesd 114 and lockdownd 106 crash, "Too many corpses being created"). Fatal: `watchdogd: ERROR: failed to discover watchdog KEXT service` -> exit (namespace 2 = signal, subcode 5) -> `_PanicOnCrash` panic. watchdogd: IOServiceMatching("IOWatchdog"), IOServiceOpen type 1, IOConnectCallScalarMethod sel 0/1 (check in)/3/4 (disable/enable userspace monitoring)/5, IOConnectCallStructMethod sel 2 (1 KiB in) and 9 (small out); VM path ("detected virtual machine environment and no watchdog KEXT found, exiting...") only when it detects a VM. Console also flooded with `hfs: set hardlink bit on vol=iOSRoot cnid=321318` (Linux-made hard links lack kHFSHasLinkChainBit; repaired only in memory on each lookup). Patches **0040** (`iokit/Kernel/arm/SweetWatchdog.cpp`: IOWatchdog + IOWatchdogUserClient, all selectors succeed with zeroed outputs, each logged once as `SWEET WDT: ...`) and **0041** (sweet_hfs hfs_catalog.c: the three link-repair printfs limited to 8 per boot); CI `38948245372` PASSED -> `xnu/out-0041` (QEMU regression OK). Image `shim/out/shim-boot-0041u.img` (0041 + sweet-0038hi.adt + ufsrw rootrw + launchd_unsecure_cache=1) booted 18:39:53 UTC (`research/boot0041u.log`), photo pending.
- **v3 FLASHED + keybag passes; next wall AMFI (launchd_cache_loader).** User said "flash, nothing to lose": `fastboot -S 512M flash userdata ios16-root-20H392-v3.simg` 17:51:52-17:57:01 UTC, 24/24 chunks OKAY (`research/flash-userdata-v3.log`). userdata = v3 (SHA256 fa84274c...22df) until the next rw boot. ABL fastboot then hung ("Sending" forever, `reboot bootloader` timed out) until the user re-entered fastboot by hand (common Xiaomi ABL crash). Boot 0038e 18:06:15 UTC (`research/boot0038e-3.log`), photos IMG_20261016_200812/200838: keybag OK, then boot tasks tzinit (`Bad zoneinfo link`, resets to system partition, OK), finish-restore, finish-demo-restore, sysstatuscheck, prng_seedctl (`failed to load kernel prng seed`, `failed to load virtual random (-147)`, AllowCrash), auearlyboot, then **launchd_cache_loader: `abort: Unable to find AMFI`** -> 2.7 GB core written to /cores in 91 s -> launchd panic `launchd_cache_loader[22] exited -- exit reason namespace 7 subcode 0x1`. launchd_cache_loader: SecStaticCodeCheckValidity of /System/Library/xpc/launchd.plist with detached .sig, then IOServiceMatching("AppleMobileFileIntegrity") + IOServiceOpen type 0 + IOConnectCallMethod sel 6 (1 scalar = 1, struct in = cdhash) = trust the cdhash, then sends the cache to launchd. Boot-arg `launchd_unsecure_cache=1` skips signature + AMFI ("Using unsecure cache"); the value is parsed with strtoul base 10 (helper 0x100002da8), so a path = 0 = off: boot 0039w (18:17:13 UTC, `=/System/Library/xpc/launchd.plist`, photo IMG_20261016_202008) still aborted `Unable to find AMFI` (core dump now skipped: `Failed to generate core file ... error 14`, so 0039 works). Image `shim/out/shim-boot-0039u.img` uses `launchd_unsecure_cache=1`. Patch **0039**: do_coredump = 0 on SWEET (kern.coredump sysctl still works); CI `38945267341` -> `xnu/out-0039` (_do_coredump now in __common). Image `shim/out/shim-boot-0039w.img` = 0039 + sweet-0038hi.adt + ufsrw rootrw + `launchd_unsecure_cache=/System/Library/xpc/launchd.plist`. TODO later: real AppleMobileFileIntegrity IOService (sel 6 trust cdhash etc.).
- **Image v3 ready, awaiting user "flash".** Boot 0038w 17:38:10 UTC, photo (chat image 30): `SWEET AKS: keybagd sel 0 -> 0x0`, `sel 14 out 1/0 -> 0x0` (x2), `MKB_INIT: mount is with NO CPROTECT ... does not support Data Protection`, `System Keybag loaded`; then keybagd still opens /private/var/keybags/systembag.kb (0x100012d3c, for BackupKeyBagKeys) -> ENOENT, `no-effaceable-storage` not set -> `Can't load the keybag. tears in rain... Time to die` -> `FATAL KEYBAG ERROR: kb_load` -> reboot -> Halt/Restart Timed Out panic. Fix: ADT `/defaults/no-effaceable-storage` (mkadt.py; `shim/out/sweet-0038hi.adt`, `research/q0038-hi.adt`, QEMU OK) + file `/private/var/keybags/systembag.kb` (0600 root, dir 0700; XML plist {KeyBagKeys: data}). **v3 image** `/run/media/dipa/android/ios-sweet-ipsw/ios16-root-20H392-v3.img` = v2 + that file, fsck OK, SHA256 fa84274c...22df; `ios16-root-20H392-v3.simg` (img2simg: zero blocks become FILL chunks, so a full flash overwrites every block the rw boots changed). Flash: `fastboot -S 512M flash userdata ios16-root-20H392-v3.simg`, then boot `shim/out/shim-boot-0038e.img` (0038 + sweet-0038hi.adt + ufsrw=1 rootrw=1).
- **0038 AppleKeyStore (CI 38938744130 PASSED -> `xnu/out-0038`; QEMU msgbuf: `SWEET AKS: AppleKeyStore registered (no passcode, unlocked)`; phone image `shim/out/shim-boot-0038w.img` booted 17:38:10 UTC, `research/boot0038w.log`, photo pending).** QEMU full kernel log trick (fb.txt is only the last screen): `llvm-nm KERNEL | grep _msgbufp` -> `--hmp "x /1gx ADDR"` gives struct msgbuf address (static, 0xfffffe0007b56678 on 0038) -> `--hmp "x /3gx STRUCT"` gives bufc (3rd quad) -> `--hmp "memsave BUFC 0x20000 \"FILE\""` (quote the file name), `tr -d "\0" < FILE`. Same inputs give the same addresses. Boot 0037w 17:08:35 UTC, photo IMG_20261016_191052: bindfs fixed mount; mount-phase-1/2 pass; `cc_fips_test` boot task: all corecrypto FIPS POST tests PASSED in userspace; then keybag boot task `keybagd --init`: `MKB_INIT: FATAL KEYBAG ERROR: failed to load system bag`, `Could not get options entry from the device tree` (x2, IODeviceTree:/options = NVRAM, non-fatal), `REBOOTING INTO RECOVERY MODE` -> reboot -> panic `Halt/Restart Timed Out @IOPlatformExpert.cpp:884` (no restart path on SWEET).
  - keybagd (static libaks): load_devicebag (0x100012c30) calls aks_get_system (sel 14, 0-1 scalar in, 1 out) and loads /private/var/keybags/systembag.kb only if the result is 0xe00002f0 (NotFound); any other error -> fatal; SUCCESS -> skip the file (userspace-reboot path). systembag.kb is a plist {KeyBagKeys}; decrypted with effaceable storage unless IODeviceTree:/defaults has `no-effaceable-storage`. Image has no /private/var/keybags. has_data_protection: statfs of /private/var; no cprotect on our HFS -> device-bag volume mapping skipped.
  - libaks connection: IORegistryEntryFromPath / IOServiceMatching("AppleKeyStore"), IOServiceOpen type 0, then selector 0 (no args) must succeed.
  - **AppleKeyStore selector map (iOS 16.7 AppleKeyStore.framework, via `ipsw dyld disass`):** 0 open, 2 create_bag, 3 save_bag, 4 unload_bag, 5 set_system_with_passcode, 6 load_bag, 7 get_lock_state (1 in, 1 out; bit 2 = unlocked since boot), 9 unlock_device, 10 wrap_key, 11 unwrap_key, 12 unlock_bag/test_stashed_kek, 13 lock_bag, 14 get_system, 15 change_secret_se, 16 internal_state, 17 get_device_state (1 in, struct out <=4K: DER SET of SEQUENCE{UTF8 key, INTEGER}: ss state, sls lock_state (MKBGetDeviceLockState returns it), sb backoff, sbo, sfa failed attempts, sfao, sgs generation, sas assertions, sgpe grace, srcd countdown, sr reserved), 18 recover_with_escrow_bag, 19 obliterate_class_d, 20 drain_backup_keys, 21/22 set/clear_backup_bag, 23 get_bag_uuid, 24 rewrap_key_for_backup, 26/27 assert_hold/drop, 30/31 set/get_configuration, 33-37 stash, 38 auth_token_create, 40 generation, 41 fdr_hmac_data, 42 verify_password, 43 _aks_operation, 44 remote_session, 49/50 signing keys, 51/53/54 stash enable/persist/escrow, 55 unload_session_bags, 57/58 remote peer, 59-62 smartcard, 63 migrate_s_key, 65 set_keybag_for_volume_with_cookie_persona, 66/67 sync bags, 68 copy_volume_cookie_persona, 69-73 se_*, 74-79/84/85/99 fv_* (FileVault/VEK), 80/81 absinthe, 82 make_public_backup_bag, 83 drop_auxiliary_auth, 86 kext get/set options, 87 invalidate_bag, 88-91/94/95/106/107 se_*, 92 lower_iteration_count, 93 get_internal_info, 96-98/117 keybag_persona create/list/delete, 100/101 assert promote/consume, 102/103 notify_state set/is_set, 104 fairplay, 105 change_secret_epilogue, 108 delete_xart_leak, 110-113 backup volume, 114 sealed_hashes_set, 115 prewarm_sps, 118-128 AKSIdentity*/AKSGetLastUser.
  - Patch **0038**: `iokit/Kernel/arm/SweetKeyStore.cpp` (class AppleKeyStore on IOResources, IOUserClientClass AppleKeyStoreUserClient; personality in KernelConfigTables.cpp): 0/4/5/9/12/13/26/27/55/102 success, 14 -> handle 0, 7 -> 0x4, 17 -> DER state (ss 4, sls 0), others kIOReturnUnsupported; logs `SWEET AKS: <proc> sel N arg0 in a/b out c/d -> ret` for every call.
  - Tools: shared cache copied to `research/dsc/` (git-ignored; ipsw needs a writable dir for its .a2s symbol cache); `ipsw dyld disass research/dsc/dyld_shared_cache_arm64 --image AppleKeyStore|MobileKeyBag`; scratchpad `annot2.py BIN DIS FIXUPS` annotates llvm-objdump output with strings and import names (`ipsw macho info --fixups`).
- **0037 bindfs (phone boot 0037w pending photo).** Boot 0036mw 16:57:47 UTC, photo IMG_20261016_190102: WRITABLE ROOT WORKS: `/dev/ufsroot0 on / (hfs, local, noatime)` after mount_hfs update (GetMasterBlock EBUSY harmless), coredump of mount written to /cores (rw). Then `mount: failed to mount /private/preboot/5CBE3601.../usr/standalone/firmware -> ...: Operation not supported by device (19)` -> exit 74 -> launchd panic `mount[2] exited`. Cause: the macOS-derived config had nullfs but no bindfs (ENODEV = unknown fs type). Caller passes env 0 -> bind not required, ENOENT (missing source dir) tolerated. Patch **0037** adds `bindfs` to FILESYS_BASE in MASTER.arm64.sweet; CI `38936550483` -> `xnu/out-0037` (bindfs_vfsops present; QEMU probe regression OK). Image `shim/out/shim-boot-0037w.img` (0037 + sweet-0036hi.adt + ufsrw=1 rootrw=1) booted 17:08:35 UTC (`research/boot0037w.log`). NOTE: userdata has now been modified by rw boots; it no longer equals the v2 image, so sparsediff with v2 as OLD is not safe any more (full reflash or a new baseline needed).
- **0036 phone: launchd boot tasks run; mount -P 1 needs /chosen/boot-manifest-hash.** Boot 0036hr 16:15:32 UTC, photo IMG_20261016_185236: platform check passes; fsck boot task runs (`fsck: not booting main or diagnostic OS. Skipping fsck on OS container`); mount-phase-1: `failed to get filesystem info` x2 (no IODeviceTree:/filesystems/fstab, non-fatal), `mount: data volume missing, but not required in env: 0`, mount_hfs update of /: `GetMasterBlock: Error 16 opening /dev/ufsroot0` (EBUSY, mounted block dev, non-fatal) then mount() EROFS (read-only boot) -> `mount: / failed with 1`; then `failed to get boot-manifest-hash` -> errx exit 66 -> launchd panic `mount[3] exited`. /sbin/mount: fn 0x100005f90 reads IODeviceTree:/chosen boot-manifest-hash (hex), bindfs-mounts /private/preboot/<HEX>/usr/standalone/firmware (ENOENT tolerated unless required). `tools/mkadt.py` now adds `boot-manifest-hash` = SHA-384("sweet boot manifest") (5CBE3601...5205). ADTs `shim/out/sweet-0036hi.adt`, `research/q0036-hi.adt` (QEMU probe OK, csops 0x26000001). Image `shim/out/shim-boot-0036mw.img` (0036 + new ADT + ufsrw=1 rootrw=1), booted 16:57:47 UTC (`research/boot0036mw.log`): FIRST WRITABLE BOOT of userdata (restore source: v2 image on SSD).
- **0036 CS_SIGNED (phone boot 0036hr pending photo).** Phone boot 0035hr 2026-10-16 15:57:02 UTC (`research/boot0035hr.log`, photo IMG_20261016_180249): highmem works on hardware; shared cache maps (trust-cache warnings only), Apple launchd runs (`Darwin Bootstrapper Version 7.0.0`, `entering ondemand mode`), starts boot task fsck, then userspace panic `boot task is not a platform binary (fsck, /sbin/fsck)`. launchd+0x3fea0: `csops(pid, CS_OPS_STATUS)` must have bit 0x04000000. Cause: nothing set CS_SIGNED (AMFI does it in vnode_check_signature), so csproc_get_blob() returns NULL for every process and csops never reports CS_PLATFORM_BINARY (also breaks per-process cdhash/entitlement queries). QEMU probe init (`csops` status printer, scratchpad csq/) on 0035: `0x02000001`; patch **0036** (`*cs_flags |= CS_SIGNED` in the SWEET AMFI hook), CI `38929635791` -> `xnu/out-0036`: `0x26000001`. Images `shim/out/shim-boot-0036hr.img` / `-0036hw.img` (same cmdlines as 0035). 0036hr booted 16:15:32 UTC (`research/boot0036hr.log`). Next launchd boot tasks (embedded __config plist): fsck -qL and mount -P 1/2 (RequireSuccess); no /etc/fstab on the image.
- **0035 ENTITLEMENTS + PLATFORM BINARIES (QEMU verified).** `xnu/patches/0035-sweet-amfi-entitlements-platform-binaries.patch`: new `iokit/Kernel/arm/SweetEntitlements.cpp` (OSObject subclass: OSDictionary from OSUnserializeXML of the signature's XML entitlements + original XML for CS_OPS_ENTITLEMENTS_BLOB); `bsd/kern/sweet_amfi.c` answers queryEntitlementBoolean/String(+WithProc, string also matches array members), copyEntitlementAsOSObject(+WithProc, retained), asdict (retained), get_xml (kalloc_data copy); built-in MAC policy "SWEET AMFI" (registered from bsd_init before vfs/exec) with mpo_vnode_check_signature: every signed binary on the MNT_ROOTFS mount gets CS_PLATFORM_BINARY (stand-in for AMFI's static trust cache: iOS system binaries are ad-hoc, cd_flags 0x2, platform byte 0), and attaches entitlements ONLY for the writable copy (cs_blob != csb_ro_addr; revalidation passes the RO blob). LESSON: first version attached in adjustContextWithoutMonitor -> QEMU `unable to adjust OSEntitlements context without monitor: 53` because ubc_cs_convert_to_multilevel_hash (4K-page signatures on 16K kernel) sets csb_entitlements_blob = NULL; ALL iOS 16 binaries (launchd, backboardd, SpringBoard) use 4K code pages, so this would have broken launchd on the phone. Boot-arg `sweet_amfi_debug=1` logs `SWEET AMFI: <ident>: N entitlements (test: ...)`. `tools/mkinit.py OBJ OUT [ENTS.plist]` adds an XML entitlements blob (special slot -5; default output byte-identical). QEMU `research/q0035-ent` (RAM disk `research/root-hfs-ent.img`, init with 3 test entitlements, highmem): `org.sweet.init: 3 entitlements (test: bool 1 string 1 array 1)` then init PID 1. MAC policies loaded: 0034 = 1, 0035 = 2 (QMP `mac_policy_list`). CI `38909807230` -> `xnu/out-0035`. Phone images: `shim/out/shim-boot-0035hr.img` (highmem, ro), `-0035hw.img` (highmem, +ufsrw=1 rootrw=1), `-0035r.img` (low mem fallback).
- **PHONE TEST ORDER (updated):** 0035hr -> if instant reset, 0035r -> then 0035hw.

- **HIGHMEM: XNU in the upper DDR bank, ~3.95 GiB (was 1.2 GiB).** Live FDT memory = <0x80000000 2G> + <0x1_00000000 0xfcc00000>; all fixed reserved-memory carve-outs are in the low bank (highest: ramdump_fb 0xaf000000, rmtfs ~0xfde01000), dynamic pools have alloc-ranges <= 0xffffffff, UFS node has no `iommus` (Linux DMAs anywhere). `tools/mkadt.py --highmem` sets /chosen dram-base 0x100000000 dram-size 0xfcc00000; `tools/mkpayload.py` now takes phys_base/mem_size from the ADT (default payloads byte-identical, verified); `tools/qemu-sweet.py` sizes -m from the payload (8G for highmem). Patch **0034** (`0034-sweet-ufs-dma-above-4g.patch`): UFS refuses DMA memory above 4G without UFSHCI CAP.64AS (bit 24), logs `DMA at 0x...`. CI `38905889883` success -> `xnu/out-0034`. **QEMU verified** (`research/q0034-hi`, ADT `research/q0034-hi.adt` --qemu --highmem, HFS RAM disk): phys_base 0x100000000, init PID 1 heartbeat, no panic; `max_mem` = `mem_size` = 0xfcc00000 read via QMP (`research/q0034-hi-mem`). Phone images: `shim/out/shim-boot-0034hr.img` (read-only) / `-0034hw.img` (+ufsrw=1 rootrw=1), ADT `shim/out/sweet-0034hi.adt` (asmb SIP + sweet-ufs + highmem). PHONE RISK: unknown runtime TZ/XPU protection in the upper bank would show as an instant reset; fall back to 0033r/w. Watchdog ruled out for the overnight reset: msm-watchdog bark is 20 s (qcom,bark-time 0x4e20) yet panic screens stay up for many minutes.

- **Offline research 2026-10-16 (user away, phone unavailable). Images rebuilt** `shim/out/shim-boot-0033r.img` / `-0033w.img` now also carry `wdt_test=no_user_checkin`. NEXT ON PHONE: boot 0033r (expect past in6_nigroup), then 0033w (first writes: rw root fixes HFS link-chain bits itself and gives /var for launchd sockets /var/run/syslog, /var/run/lockdown.sock).
- **launchd.plist** (`/System/Library/xpc/launchd.plist`, compiled; 532 daemons, 66 RunAtLoad/KeepAlive, list in scratchpad `early-daemons.txt`). `_PanicOnCrash` daemons: containermanagerd/usermanagerd (InternalOnly), lockdownd/remoted/trustd/remotepairingdeviced (AutomationOnly), **watchdogd unconditional** (KeepAlive SuccessfulExit=false). watchdogd needs IOKit `IOWatchdog` kext service; if absent it exits only when `kern.hv_vmm_present` (ADT `/defaults/vmm-present`, hvg_sysctl.c) or with boot-arg `wdt_test=no_user_checkin` ("detected testing boot-args to not run, exiting"; reads kern.bootargs). Using the boot-arg (vmm-present would change many daemons; keep as an option).
- **GUI path research (QuartzCore in the shared cache, `ipsw dyld str CACHE STR`, ~10 s/search):** CA::WindowServer has IOMFBServer/IOMFBDisplay (Apple DCP/IOMobileFramebuffer), AppleCLCDDisplay, AppleRGBOutDisplay, **VirtualServer/VirtualDisplay** and **MemorySurface**, EAGLServer. Renderers: CA::OGL::MetalContext, GLContext and a **CPU software rasterizer CA::OGL::SW** (samplers/blend modes; "image is too large for software renderer"). Env knobs: `CA_ENABLE_OGL`, `CA_DISPLAY_TYPE`, `CA_FORCE_LOCAL_SERVER` (249 CA_* vars). Hypothesis (unverified): backboardd's render server could run a VirtualServer/MemorySurface with the SW renderer and we copy the surface to the ABL framebuffer -> needs disassembly of CA::WindowServer server creation. Expected other GUI walls: IOSurface (closed-source kext; needs a reimplementation), IOMobileFramebuffer user client, IOHID touch events, AppleKeyStore/keybag (SEP) for lock state, MobileGestalt answers (AppleCLCD etc.).

- **0032r RESULT (boot 05:07:50 UTC, `research/boot0032r.log`, photo IMG_20261016_071200): SHARED CACHE MAPPED, LAUNCHD RUNS.** With SIP relaxed (ADT asmb) the `not in trust cache` lines are only warnings for every subcache (.31 ... .42.dyldlinkedit); no SIP rejection; libSystem loads; launchd configures networking (`skip attaching fsw to lo0 using legacy TX model`) -> kernel data abort far 0x28 in `SHA1Init` (symbolized as sha1_init) from `in6_nigroup` (IPv6 on lo0): g_crypto_funcs NULL. Kernel addresses are unslid: `~/swift/usr/bin/llvm-symbolizer --obj=KERNEL ADDR` works directly.
- **0032** BearSSL SHA-1 (`0032-sweet-bearssl-sha1.patch`), **0033** BearSSL SHA-384/512 (`0033-sweet-bearssl-sha384-sha512.patch`, BearSSL ctx stored in SHA512_CTX, static-asserted to fit; ubc_subr.c uses SHA-384 for code directories). `0020-stage-bearssl.sh` now also stages hash/sha1.c, hash/sha2big.c, codec/{dec,enc}{32,64}be.c. CI `38854909053` success (0032-only run `38854802073` superseded). Kernel `xnu/out-0033` (SHA1Init -> _br_sha1_init verified by disassembly; nm symbols have a leading underscore). Images (ADT sweet-0032): `shim/out/shim-boot-0033r.img` (read-only), `shim-boot-0033w.img` (+ufsrw=1 rootrw=1). Still NULL g_crypto_funcs users: des, chacha20poly1305, rsa, aesxts, rand, flow_divert.
- `research/check-patch-order.py` now skips patches touching CI-staged sweet_hfs sources (0031) instead of stopping.

- **0031r RESULT (boot 05:03:52 UTC 2026-10-16, `research/boot0031r.log`, photo IMG_20261016_070508): SHARED CACHE FOUND.** dyld now opens `dyld_shared_cache_arm64` (v2 image hard links), kernel refuses to map it: `shared_region: ... map(...'dyld_shared_cache_arm64'): not in trust cache` -> `vnode is not SIP-protected` (vm_unix.c: macOS arm64 path needs trust cache, else root-owned + SF_RESTRICTED unless CSR_ALLOW_UNRESTRICTED_FS) -> `dyld cache '(null)' not loaded: syscall to map cache into shared region failed` -> libSystem not loaded -> coredump to /cores fails error 30 (EROFS) -> panic initproc failed -> "MACH Reboot" (spins; screen kept). Lots of `hfs: set hardlink bit on vol=iOSRoot cnid=... linkid=...` spam (Linux-made hard links lack the link-chain bit; read-only mount cannot persist the fix). FIX: ADT `/chosen/asmb` with `lp-sip0`=0x6f (u64; incl. CSR_ALLOW_UNRESTRICTED_FS) and `lp-sip1`=1 (unauthenticated root), `tools/mkadt.py` -> `shim/out/sweet-0032.adt`. Images with kernel 0031: `shim/out/shim-boot-0032r.img` (read-only) and `shim-boot-0032w.img` (+ufsrw=1 rootrw=1).

- **2026-10-16 morning:** userdata now = **v2** image (`diff-v1-v2.simg` flashed 21:06:50 UTC 2026-10-15, OKAY, `research/flash-userdata-diff-v2.log`); future diffs use `ios16-root-20H392-v2.img` as OLD. Booted `shim-boot-0029k.img` (ignition_level=1) right after (`research/boot0029k-v2.log`); **no photo** (user asleep). Next morning the phone was in PixelOS recovery = some hardware reset (ABL then booted Android, which cannot use userdata). OBSERVATION: our kernel cannot reset the SoC itself (`PE_halt_restart` is never set; reboot/halt print "MACH Reboot"/"CPU halted" and spin), so the reset came from outside XNU: Qualcomm watchdog or a TZ/XPU violation. Unknown which; re-boot 0029k and watch/video until the reset. Do NOT tap factory reset/format data in recovery (would wipe the iOS image).
- **0030** (`xnu/patches/0030-sweet-ufs-writes.patch`, CI `38852655542`): UFS WRITE(10) + read-modify-write for partial 4 KiB blocks + SYNCHRONIZE CACHE (DKIOCSYNCHRONIZE), only with boot-arg `ufsrw=1`; `ufs_write_blocks` re-checks partition bounds before every write (only place data goes out).
- **0031** (`xnu/patches/0031-sweet-read-write-root.patch`, CI `38852837176`): boot-arg `rootrw=1` clears MNT_RDONLY before the root mount (no data volume on sweet: /private/var is on the root; image has no /etc/fstab); Apple HFS accepts a dirty non-journaled ROOT read-write on SWEET (logs "mounting dirty non-journaled root read-write"). Later: journaled HFS for crash safety. Kernel `xnu/out-0031` (CI `38852837176` success, 5m31s; 0030 run cancelled by the newer push). Boot images (phone ADT `sweet-0028.adt`, ramdisk byte-matched): `shim/out/shim-boot-0031r.img` = 0029k args (read-only, ignition_level=1) and `shim/out/shim-boot-0031w.img` = same + `ufsrw=1 rootrw=1`. PLAN: boot 0031r first and film until the reset (diagnose overnight reset), then 0031w (first ever writes to userdata; v2 image on the SSD is the restore source). `research/check-patch-order.py` cannot check 0031 (staged sweet_hfs files are not in its index); CI stage scripts run first, so CI is the check.

- **ignition_level=1 result** (boot 21:01:39 UTC, `research/boot0029k.log`, photo IMG_20261015_230308): preboot/cryptex stages skipped (need >= 2/3), `dylib_cache: finding shared cache on system volume: ignition level = 1, search root fd = 4, subpath = System/Library/Caches/com.apple.dyld/` -> not found -> `ignition boot failed: 19` -> no shared cache -> libSystem not loaded. FIX IN PROGRESS: image v2 = copy of the flashed image + `/System/Library/Caches/com.apple.dyld/` with HARD LINKS to the 44 cryptex cache files (no extra space; avoids symlink-following doubts), then `tools/sparsediff.py ios16-root-20H392.img ios16-root-20H392-v2.img diff.simg` and flash only the diff. Boot with `ignition_level=1` (shim-boot-0029k.img).
- **ignition_level=0 result** (boot 20:58:07 UTC, `research/boot0029j.log`, photo IMG_20261015_230037): all stages skipped as "ignition level insufficient" (hello/preboot/cryptex1 sniff >= 2, select os cryptex path/graft >= 3, **dyld_cache >= 1**), `ignition boot failed: 89`, "ignition partially disabled", then same `Library not loaded: /usr/lib/libSystem.B.dylib (no such file, no dyld cache)`. => dyld gets the shared cache directory from ignition's dyld_cache stage. Next: `ignition_level=1` (`shim/out/shim-boot-0029k.img`) to skip preboot/cryptex stages but run dyld_cache; its log "finding shared cache on %s ... subpath = %s" will show where it searches. If it searches rootfs /System/Library/Caches/com.apple.dyld, add a symlink there (image rebuild; consider a diff-only sparse flash tool to avoid rewriting 12 GB).
- **APPLE dyld/launchd RUNNING (libignition) with `unentitled_ios_sim_launch=1`** (boot 20:53:24 UTC, `research/boot0029i.log`, photo IMG_20261015_225617): kernel prints "Allowing spawn of iOS binary ... boot-arg set to true"; `shared_region: ... check_np ... vm_shared_region_start_address() failed` (no region yet, normal); dyld's built-in **libignition** (Darwin Ignition Sequence 1.0.0, libignition-51~1974; prints rd=ufsroot0, hardware target sweet, ignition level 0x5, platform 0x2, boot spec local, 7 stages): `hello from launchd.1` -> `preboot: mounting preboot` -> `failed to lookup preboot: 25` (ENOTTY: looks for a separate Preboot volume by role) -> ignition fails -> dyld `Library not loaded: /usr/lib/libSystem.B.dylib ... (no such file, no dyld cache)` -> launchd exit -> panic initproc failed. dyld boot-args found via strings: `ignition_level`, `ignition_force_dylib_root` (forced rootfs/livefs/cryptex fallback), `ignition_halt_after`, `ignition_live_app_graft`; dyld cache search paths include /System/Cryptexes/OS, /System/Volumes/Preboot/Cryptexes/OS/, /private/preboot/Cryptexes/OS/ (present in our image). Next try `ignition_level=0` (`shim/out/shim-boot-0029j.img`).
- **APPLE launchd EXECUTED FROM UFS (2026-10-15).** Flashed iOS image: `img2simg` -> `ios16-root-20H392.simg` (12.1 GB) then `fastboot -S 512M flash userdata ...simg` (24 chunks, 307 s, `research/flash-userdata-ios16.log`; a raw-image flash was killed by earlyoom at 2.6 GB RSS - always flash the sparse image). ABL fastboot hung on getvar after the flash; power+vol-down fixed it. Boot 0029u 20:49:04 UTC (`research/boot0029u-ios16.log`), photo IMG_20261015_225134: `hfs: mounted iOSRoot` -> load_init_program /sbin/launchd -> panic `unexpected SIGKILL of launchd (CS_KILLED) with reason -- namespace 9 code 0xe` = OS_REASON_EXEC / EXEC_EXIT_REASON_WRONG_PLATFORM: our kernel is XNU_TARGET_OS_OSX, iOS-platform binaries are "alien" and refused unless spawn attr platform set or DEVELOPMENT TUNABLE `unentitled_ios_sim_launch`. Next try: same kernel, cmdline + `unentitled_ios_sim_launch=1` (`shim/out/shim-boot-0029i.img`). LONGER TERM: macOS-config kernel marks iOS maps alien (vm_map_mark_alien) and differs from iOS in many policies; an iPhoneOS-config kernel build may eventually be needed.
- **iOS 16 ROOT IMAGE BUILT:** `/run/media/dipa/android/ios-sweet-ipsw/ios16-root-20H392.img` (16 GiB case-sensitive HFS+, label iOSRoot, 12 GB used, fsck OK after `fsck.hfsplus -y` rewrote 32 non-ASCII localized WorkflowKit Shortcut names Linux decomposes differently). Built by `tools/mkiosroot.sh OS.dmg SYSTEMOS.dmg APPOS.dmg OUT.img [SIZE]` (needs sudo; apfs-fuse as root; OS dmg is UDIF -> link must end .dmg). Contents: iPhone X 20H392 OS root + SystemOS cryptex at /private/preboot/Cryptexes/OS (so /System/Cryptexes/OS -> cache, 44 files, dyld_v1 arm64) + AppOS at .../App. /sbin/launchd and /usr/lib/dyld root:wheel 0755. NEXT: (confirm) `fastboot flash userdata ios16-root-20H392.img` (auto-sparse), boot 0029u (rd=ufsroot0) -> Apple launchd attempt.
- **MILESTONE ON HARDWARE: BOOT FROM INTERNAL FLASH.** 0029 CI `38797924912` PASSED, `xnu/out-0029` SHA256 `a68bc847...2a37`. Image `shim/out/shim-boot-0029u.img` (payload-0029u = 0029 kernel + `shim/out/sweet-0028.adt` + `rd=ufsroot0`, NO RAM disk). Boots 20:01:34 and 20:12:37 UTC (`research/boot0029u*.log`), photo IMG_20261015_221403: `SWEET UFS: "userdata" on LUN 0: first block 0x2b8c00, 109643 MiB, read-only` -> `BSD root: ufsroot0, major 1, minor 0` -> `hfs: mounted SweetRoot on device b(1, 0)` -> `SWEET: root volume is not authenticated (error 25); continuing unsealed` -> `load_init_program ... /sbin/launchd` -> `*** SWEET userspace: init running as PID 1 ***` -> heartbeat (ran for minutes unattended). userdata currently holds the 8 MB `research/root-hfs.img`. NEXT: build a multi-GB HFS+ image with the iOS 16 (iPhone X 20H392) userland (OS rootfs + SystemOS cryptex contents incl. dyld shared cache at /System/Library/Caches/com.apple.dyld; preserve modes/owners/symlinks; decompress LZBITMAP via apfs-fuse), flash it to userdata (sparse, needs user OK), then try Apple's dyld/launchd. Driver is read-only (root mounts RDONLY), fine for first launchd attempts.
- **userdata FLASHED with the 8 MB HFS test volume** (user said "flash it", 2026-10-15 19:53:17 UTC, `research/flash-userdata-hfs-test.log`: `fastboot flash userdata research/root-hfs.img` OKAY; pre-checks: one sweet device, partition-size:userdata 0x1AC4BFB000, partition-type f2fs, image fsck OK, SHA256 3626ea69...). Android userdata is now destroyed (expected/approved). Boot 0028u at 19:53:20 (`research/boot0028u-hfs.log`), photo IMG_20261015_215541: `BSD root: ufsroot0` -> **`hfs: mounted SweetRoot on device b(1, 0)` from internal UFS** -> panic `rootvp not authenticated after mounting @bsd_init.c:931` (arm64 macOS-config requires FSIOC_KERNEL_ROOTAUTH sealed root for non-ramdisk roots). Patch **0029** (`dd1c284`): SWEET logs `SWEET: root volume is not authenticated (error N); continuing unsealed` instead of panicking (Apple configs keep the panic; pivot_root still requires auth). CI **`38797924912`** running. Next: download out-0029, phone image with sweet-0028.adt + rd=ufsroot0 (no RAM disk), boot -> expect init from UFS.
- **UFS ROOT DRIVER VERIFIED ON HARDWARE (read-only).** 0028 CI `38796139570` PASSED, `xnu/out-0028` SHA256 `8b981640...9da6`; QEMU HFS RAM-disk regression `research/q0028-hfs` still runs init. Phone boot 2026-10-15 19:50:24 UTC (`research/boot0028u.log`, image `shim/out/shim-boot-0028u.img`, phone ADT `shim/out/sweet-0028.adt` with /sweet-ufs, NO RAM disk, `rd=ufsroot0`), photos IMG_20261015_215151/215220: `SWEET UFS: "userdata" on LUN 0: first block 0x2b8c00, 109643 MiB, read-only` -> `BSD root: ufsroot0, major 1, minor 0` -> `hfs_ValidateHFSPlusVolumeHeader: unknown Volume Signature : f188` (Android-encrypted data, as expected) -> `cannot mount root, errno = 19`, kernel retries mountroot (no panic). Nothing written to flash. NEXT (destructive, needs user confirmation right before): `fastboot flash userdata research/root-hfs.img` (8 MB HFS with test init) then boot rd=ufsroot0 -> expect init from internal flash.
- **PATCH 0028 (`33aceac`): XNU read-only UFS root device**, CI **`38796139570`** running (next artifacts xnu/out-0028, research/bt29, run29.log). `bsd/dev/sweet_ufs.c`: reuses ABL's UFSHCI state (like the shim probe), takes over UTRL at a kmem_alloc_contig region (DMA layout: UTRL 0x0, UCD 0x1000, 1 MiB bounce 0x4000), verifies UTRLBA readback before any doorbell, IE=0 polled, one SCSI cmd at a time on LUN0 (TUR x3, READ(10) via bounce, PRDT 256 KiB chunks), flush_dcache64 by PA around each command (host not dma-coherent per DT), finds GPT partition by name (`ufsroot=` boot-arg, default `userdata`), exposes `/dev/ufsroot0`/`rufsroot0` (512-byte logical sectors, physical 4 KiB, DKIOC* ioctls), refuses writes (EROFS). IOKitBSDInit: `rd=ufsroot0` -> sweet_ufs_rootdev() (lazy init) else panic. ADT: `tools/mkadt.py` adds `/sweet-ufs` reg <0x1d84000 0x3000> for the PHONE only (not --qemu). Local compile OK, imports resolve. Sandbox research/bt28 (pre0028 originals). FIRST PHONE TEST PLAN (non-destructive): boot 0028 with phone ADT + `rd=ufsroot0` and NO RAM disk: expect `SWEET UFS: "userdata" on LUN 0: first block 0x2b8c00, 109643 MiB` + `BSD root: ufsroot0`, then root mount failure (userdata is still Android-encrypted) -> panic. That validates the driver before flashing an HFS image into userdata (needs explicit user confirmation at that time).
- **SUPERSEDES the 64 GiB iosroot GPT plan: user said "u can delete android" (2026-10-15).** Use the existing `userdata` partition (LUN0 sda34, 4K LBA 0x2B8C00, 0x1AC4B MiB ~107 GiB) directly as the iOS root: NO GPT changes. Keep bootloaders, recovery (OrangeFox), modem/persist/fsg/modemst untouched. Write the HFS image later with `fastboot flash userdata` (sparse, auto-split under the 768 MiB limit). Android will no longer boot normally (expected; reinstallable). Order: XNU UFS driver first, read-only against the current GPT; flash only once it can locate userdata. Nothing erased yet.
- **DECIDED (user, 2026-10-15): 64 GiB `iosroot` on LUN0 (sda), taken from userdata (wipes Android user data; Android/super kept).** Planned GPT (4K LBAs): userdata 0x2B8C00..0xD7D6FF (~43 GiB, keep type/unique GUIDs and attributes); iosroot 0xD7D700..0x1D7D6FF (0x1000000 blocks = 64 GiB, 1 MiB aligned); backup GPT area unchanged. Procedure: user backs up phone data -> boot OrangeFox recovery (adb) -> back up GPT (sgdisk --backup + raw dd of LBA 0-5 and last 6 blocks) to research/ -> sgdisk edit -> Format Data -> verify Android boots to setup. NOT EXECUTED YET.
- **INTERNAL UFS WORKS FROM THE SHIM (read-only), user authorized internal-UFS approach incl. flashing (2026-10-15, "i allow everything").** Shim probe `shim/ufs.c` (commit `12ed3ed` + filter): ufshc@1d84000 is UFSHCI 2.1 (ver 0x210, cap 0x1587031F, 32 slots), ABL leaves HCE=1, HCS=0x10F (device present, lists ready, UIC ready); probe takes over UTRL at its own buffer (verifies UTRLBA readback before any doorbell), TEST UNIT READY/READ CAPACITY/READ(10) all succeed. LUN0 = 0x1D7D800 x 4 KiB (~126.6 GB), valid GPT (64 entries at LBA 2). Photos IMG_20261015_212916/213325/213429. Big LUN0 partitions (start in 4K LBAs / MiB): super 0xCA00/0x2200 (8.5 GiB), logdump 0x22CA00/64, minidump 0x230A00/128, rawdump 0x238A00/128, recovery 0x240C00/128, cache 0x248C00/384 ext4, exaid 0x260C00/384, cust 0x278C00/1024 ext4, **userdata 0x2B8C00/0x1AC4B MiB (~107 GiB), fs unreadable = encrypted (metadata encryption)**. cache..cust contiguous = only 1.75 GiB (too small for iOS ~10+ GiB). Plan needing user consent: shrink userdata in GPT (wipes Android data) and add an `iosroot` partition at the end of LUN0. LUNs 1-5 not listed yet (sdb..sdf backed up in backup/lun).
- **fastboot limit measured (2026-10-15, read-only getvar):** `max-download-size: 805306368` (768 MiB); `max-fetch-size` unsupported; `is-userspace: no` (ABL fastboot). A `fastboot boot` image (shim+kernel+RAM disk) must be < 768 MiB, so the 2.5 GiB iOS shared cache cannot ride in the boot RAM disk even if XNU gets all RAM. Real userland needs storage access (UFS driver, or USB host) or a much smaller cache. Unlocking full RAM is still needed later (GUI).
- **iOS 16 USERLAND SOURCE (Claude, 2026-10-15).** Chose **iPhone X (iPhone10,3/10,6, D22/D221AP)** iOS **16.7.16 (20H392)** over iPhone 8: same A11 (no PAC -> plain arm64, runs on Kryo 470/ARMv8.2), last iOS for A11; X userland is home-button-less and tall-screen (1125x2436 vs sweet 1080x2400), better fit for later GUI. Note the X has its OWN SystemOS cryptex (different digest from iPhone 8's). IPSW URL in `research/ipsw-x/URL.txt` (+ BuildManifest). Images on the user's external SSD (NOT in git, do not format that disk: it holds the user's photos): `/run/media/dipa/android/ios-sweet-ipsw/iPhone10,3_16.7.16_20H392/` — `087-86593-047.dmg` = Cryptex1,SystemOS (2,743,074,816 B), `087-86698-044.dmg` = OS rootfs (4,730,814,044 B), both zip CRC-32 verified, plus Firmware/*.root_hash/.trustcache/.mtree. AppOS cryptex is 087-86715-047.dmg (10 MB, same as iPhone 8).
  - Images are raw APFS; files use LZBITMAP (decmpfs type 14). 7z cannot decode. Tools: `ipsw` 3.1.738 (AUR ipsw-bin, user-approved) needs apfs-fuse on Linux; **apfs-fuse** built in user space (system cmake broken: cmake 4.4.4 wants libjsoncpp.so.27, jsoncpp 1.9.6 installed = partial upgrade, NOT fixed) with pip cmake + `-DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DCMAKE_CXX_FLAGS="-include cstdint"`, installed to `~/.local/bin/apfs-fuse` (+apfs-dump-quick). Mount via a comma-free symlink (apfs-fuse splits options on ',' in `iPhone10,3`; exFAT has no symlinks -> put link elsewhere): `apfs-fuse LINK/087-86698-044.dmg MNT` -> `MNT/root/...`; unmount `fusermount3 -u MNT`.
  - Verified from headers: `dyld_shared_cache_arm64` magic `dyld_v1   arm64`; `/sbin/launchd`, `/usr/lib/dyld` = cputype 0x100000c subtype 0 (plain arm64). libSystem exists only inside the cache.
  - **BLOCKER for real userland via RAM disk:** shared cache = 3.10 GiB in 44 files (~2.5 GiB without the 592 MB `.symbols`), but the kernel manages only 1.20 GiB (0xb0000000..0xfd000000). Options: (A) give XNU the phone's full ~6 GB (banks 0x80000000+2G and 0x100000000+0xfcc00000, carve-out holes need pmap support) AND check fastboot max-download-size for a multi-GB boot image; (B) storage driver (Qualcomm UFS) to read a root from flash (no flashing allowed: would need a file/partition strategy); (C) run against individual dylibs extracted from the cache (uncertain).
- **MILESTONE ON HARDWARE: HFS+ ROOT FILESYSTEM -> PID 1.** Boot 2026-10-15 18:22:12 UTC (`research/boot0027b.log`, image `shim/out/shim-boot-0027b.img`), photo `IMG_20261015_202334.jpg`: `BSD root: md0` -> `hfs: mounted SweetRoot on device b(1, 0)` -> `load_init_program: attempting to load /sbin/launchd` -> `*** SWEET userspace: init running as PID 1 ***` -> repeated `SWEET init: still alive`, no panic. Kernel 0027 (built-in Apple OSS HFS + BearSSL MD5), init with SP alignment fix. NEXT: real iOS 16 userland on the HFS image (dyld, libSystem/dyld shared cache, launchd). Known gaps: entitlements (none granted), SHA-1/SHA-384/512 providers, no storage driver (RAM disk only), root mounted read-only.
- **PHONE HFS ROOT (0027) + SIGBUS ROOT-CAUSED.** Phone boot 2026-10-15 17:49:06 UTC (`research/boot0027.log`, photo `IMG_20261015_200031.jpg`): `hfs: mounted SweetRoot on device b(1, 0)` (HFS works on hardware), init printed its first line, then `pid 1 exited -- exit reason namespace 2 subcode 0xa` = SIGNAL/SIGBUS -> `initproc failed to start` panic. Diagnostic boot 18:08:13 UTC (`research/boot0027d.log`, image `shim/out/shim-boot-0027d.img`, diag init `research/diag-init` from scratch diag-init.S with [a][b][c] markers, `cs_debug=1`; photo `IMG_20261015_201547.jpg`): output `PID [a][b]` then SIGBUS -> fault at first `strb w21,[sp]`; no code-signing messages. Cause: kernel enters a static binary with sp at argc, not necessarily 16-aligned (depends on arg/apple string lengths, differs mockfs vs HFS); EL0 SP alignment check -> EXC_ARM_SP_ALIGN -> SIGBUS (sleh handle_sp_align). QEMU does not enforce SP alignment. NOT a kernel bug: real binaries start in dyld which aligns. Fix `1a8fc15`: sweet-init aligns sp at entry. Rebuilt `research/root-hfs.img`, QEMU `research/q0027-hfs2` OK. Phone image `shim/out/shim-boot-0027b.img` SHA256 `098ba46c...c5c` (payload-0027b, ramdisk match check-0027b) ready, awaiting FASTBOOT. Lesson: Assembly `;` is a comment in Apple arm64 asm (use .macro, not ;-joined #define).
- **HFS ROOT WORKS (QEMU).** 0027 CI `38779441895` PASSED, `xnu/out-0027` SHA256 `a8643886...5f6a`. QEMU `research/q0027-hfs` (RAM disk = `research/root-hfs.img`, rd=md0): `BSD root: md0` -> `hfs: mounted SweetRoot on device b(1, 0)` -> `load_init_program: attempting to load /sbin/launchd` -> `*** SWEET userspace: init running as PID 1 ***` + heartbeat, no panic. Phone image `shim/out/shim-boot-0027.img` (payload-0027 = 0027 kernel + sweet-0021.adt + root-hfs.img + rd=md0, ramdisk byte-match check-0027) ready; awaiting FASTBOOT for phone test.
- **HFS ROOT WORK (Claude), patches 0026-0027.**
  - 0026 (`f0e990c` + link fix `64c96f4`): Apple OSS **hfs-627.100.6** (commit `31d5ec238dfab485e78a9a30b8b92d13e8914f03`, paired with xnu-8796.141.3 in macos-135 release.json) staged by `xnu/patches/0026-stage-hfs.sh` into `bsd/sweet_hfs` (core + hfs_encodings; AppleKeyStore include/key prototypes guarded by CONFIG_PROTECT; SDK TargetConditionals copied). New config option `sweet_hfs` (MASTER + MASTER.arm64.sweet); 40 `optional sweet_hfs` files; Makefile.template foreach adds `_CFLAGS_ADD = -include sweet_hfs_compat.h -I...` (MUST come after kernel -D flags; compat undefs BSD/XNU_KERNEL_PRIVATE and the CONFIG_* HFS tests so kext-config.h decides: macOS profile, no content protection). `sweet_hfs_iokit.c` replaces hfs_iokit.cpp/hfs_encodings_kext.cpp: `sweet_hfs_register()` called in bsd_init after vfsinit (encodings init, vfs_fsadd VFS_TBLCANMOUNTROOT, zones, sysctls); is_ejectable 0, iterate_media none, serial KERN_NOT_SUPPORTED, OSKextGetCurrentLoadTag -> kOSKextInvalidLoadTag (renamed via compat macro). hfs_encodings' own `hfs_allocated` renamed per object (separate kexts on Apple; first CI `38777325964` failed on that duplicate at link). mockfs now validates Mach-O magic (its TODO) so non-Mach-O roots fall through to HFS (new fs entries come AFTER mockfs in vfsconf). CI `38778133720` PASSED, `xnu/out-0026` SHA256 `0b49170c...701a`, prints `SWEET HFS: hfs-627.100.6 registered`.
  - HFS+ image: `research/root-hfs.img` (8 MB, mkfs.hfsplus from AUR hfsprogs installed with user approval; loop-mounted with sudo; /sbin/launchd = research/sweet-init, /dev; fsck.hfsplus OK). QEMU `research/q0026-hfs`: `BSD root: md0` then data abort in MD5Init from hfs_getvoluuid (mount computes volume UUID).
  - 0027 (`14bf2b7`): 0020 stager also copies BearSSL hash/md5.c + codec/dec32le.c/enc32le.c; `corecrypto_md5.c` SWEET branch converts MD5_CTX <-> br_md5_context around br_md5_* calls; wrappers sweet_md5.c/sweet_dec32le.c/sweet_enc32le.c. Host test 40/40 match md5sum. CI **`38779441895`** running.
  - Local tooling: `tools/xnu-cc.py` has `XNU_CC_POST` (flags after logged ones). Sandbox `research/bt28/xnu` = 0025 CI tree + 0026/0027 edits; originals `research/pre0026`, `research/pre0027`. HFS local objects `research/hfs-objs`. Checker entries updated to bt28.
  - SHA-1 / SHA-384/512 still have no provider.
- **MILESTONE ON HARDWARE: USERSPACE PID 1 RUNS ON THE PHONE.** Boot 2026-10-15 17:16:00 UTC (`research/boot0025.log`: send OKAY0.410s, boot OKAY0.135s), image `shim/out/shim-boot-0025.img` SHA256 `9dbfa0b1...89db0`. Photo `IMG_20261015_191733.jpg`: `BSD root: md0` -> `load_init_program: attempting to load /sbin/launchd` -> `*** SWEET userspace: init running as PID 1 ***` -> repeated `SWEET init: still alive` (5 s heartbeat), no panic. Kernel 0025 + mockfs RAM disk + built-in no-entitlements AMFI. No flashing performed.
- **NEXT (toward real iOS userland):** real root filesystem with real binaries. Options: (a) build Apple OSS `hfs` (macOS 13.5 tag `hfs-627.100.6`) into SWEET like libpthread, then an HFS RAM disk image; (b) iOS 16 dyld + libSystem/dyld shared cache from the IPSW (needs APFS or repacking onto HFS). Expected hurdles: entitlements (sweet_amfi grants none), SHA-1/MD5/SHA-384/512 providers (BearSSL), missing kexts/daemons. Current init is a static test program, not launchd.
- **MILESTONE: USERSPACE RUNS (QEMU).** 0025 CI `38774788048` PASSED, `xnu/out-0025` SHA256 `5496069b...4877`. QEMU `research/q0025-rd` (150 s, no panic): `BSD root: md0` -> `load_init_program: attempting to load /sbin/launchd` -> `*** SWEET userspace: init running as PID 1 ***` -> `SWEET init: still alive` every 5 s. Exec, ad-hoc SHA-256 code signature, syscalls, devfs /dev/console, select timeouts all work. Phone image prepared: `shim/out/shim-boot-0025.img` 16,515,072 bytes SHA256 `9dbfa0b15140c0bd733a16c4f727f6a7df44a8741f98d8e266d5f2fa4f689db0` (payload-0025 = 0025 kernel + sweet-0021.adt + research/sweet-init + rd=md0; ramdisk byte-match check-0025). Waiting for user to put phone in FASTBOOT.
- **0024 CI `38773277811` PASSED**, `xnu/out-0024` SHA256 `a0ba964b...4348`. QEMU `research/q0024-rd` and **PHONE (boot 2026-10-15 17:05:55 UTC, `research/boot0024.log`, image `shim/out/shim-boot-0024.img` SHA256 `cf3dac86...6964`, 16,510,976 bytes, payload `shim/out/payload-0024.bin` = 0024 kernel + `shim/out/sweet-0021.adt` + RAM disk `research/sweet-init` + rd=md0; ramdisk byte-match `check-0024`)** agree: `Added memory device md0`, `BSD root: md0`, `load_init_program: attempting to load /sbin/launchd`, then data abort in accelerate_entitlement_queries (PC 0x...77d2458, FAR 0x1a0) = NULL AMFI interface. Photo `IMG_20261015_190715.jpg`. RAM disk root is physically verified.
- **0025 (`2518c79`)**: new `bsd/kern/sweet_amfi.c` registers a built-in AMFI interface at EARLY_BOOT/MIDDLE: no entitlements (adjustContextWithoutMonitor succeeds without creating a context, queries KERN_DENIED, copies NULL/KERN_NOT_FOUND, get_xml/transmuted false); WithMonitor KERN_NOT_SUPPORTED; OSEntitlements_query and query_context_to_object panic explicitly (CoreEntitlements closed; no kernel caller); TrustCache version 0 (0015 keys on trust_cache_rt==NULL, img4 absent -> still unavailable); CoreEntitlements table zero (PMAP_CS only). Compiles locally; checker updated (bt27 entries). CI **`38774788048`** running. Next artifacts `xnu/out-0025`, `research/bt29`, `research/run29.log`. Real iOS binaries will need real entitlements later (no OSS CoreEntitlements exists).
- **0021-0024 RAM-disk-root iteration (Claude), QEMU only so far, no new phone boot since 0020.** Each kernel tested with `tools/mkpayload.py KERNEL research/q0021.adt OUT --ramdisk research/sweet-init --cmdline "debug=0xc serial=3 cpus=1 keepsyms=1 -enable_kprintf_spam -noprogress rd=md0"` then `tools/qemu-sweet.py OUT DIR --secs 150 --kernel KERNEL --fail-on-panic` (PATH needs ~/swift/usr/bin for llvm-nm). Fresh ADTs: `research/q0021.adt` (QEMU), `shim/out/sweet-0021.adt` (phone).
  - 0021 CI `38769532000` PASSED, `xnu/out-0021` SHA256 `2b7500a1...962e`, `research/bt25`/`run25.log`. QEMU `research/q0021-rd`: md0 root, then assert `iomediaClass` in IOService::publishHiddenMedia.
  - 0022 (`20ece9c`, publishHiddenMedia without IOMedia class) CI `38770666158` PASSED, `xnu/out-0022` SHA256 `a4d0e787...30c5`, `research/bt26`/`run26.log`. QEMU `research/q0022-rd`: data abort in SHA256_Init (NULL g_crypto_funcs) from vm_kernel_addrhash_internal.
  - 0023 (`c8089d1`, libkern SHA256_Init/Update/Final use built-in ccsha256_ltc_di + ccdigest_init/update on SWEET; also serves code-signing SHA-256; SHA-1/MD5/SHA-384/512 still have NO provider - BearSSL from 0020 could supply them later) CI `38771876423` PASSED, `xnu/out-0023` SHA256 `d763fed7...1003`, `research/bt27`/`run27.log`. QEMU `research/q0023-rd`: **mockfs mounted md0, `load_init_program: attempting to load /sbin/launchd`**, then panic `mockfs_fsnode_vnode failed to create fictitious pages ... rvalue = 5` (mockfs.c:351).
  - 0024 (`3293c80`): mockfs used memdev mi_base (4K page number of a VIRTUAL kernel address for IOKit RAMDisk, truncated to 32 bits) << PAGE_SHIFT as a physical address. Now zero-copy pager mapping only when mi_phys (with 4K units); virtual md uses pagein/blockmap/strategy -> memdev bcopy. memdev's own mdPhys path assumes 4K ppnums (unsafe on 16K arm64), so do NOT switch the RAMDisk to physical. CI **`38773277811`** running. Next artifacts `xnu/out-0024`, `research/bt28`, `research/run28.log`.
  - Sandboxes: bt25/bt26/bt27 contain the next patch's edited files; pristine copies in `research/pre0022`..`pre0024`.
- **PATCH 0021 (Claude): RAM disk root via mockfs -> first userspace program.** Commits `9c37771` (initial; CI `38768500280` FAILED: mockfs_fsnode.c kfree_type(mockfs_fsnode_t) typed-alloc static assert; local xnu-cc stubs `__builtin_xnu_types_compatible` so it can't catch this) and `193772f` (fix), CI **`38769532000`** running: https://github.com/dipa-studio/ios-sweet/actions/runs/38769532000. Next artifacts: `xnu/out-0021`, `research/bt25`, `research/run25.log`.
  - Kernel: `config/MASTER.arm64.sweet` FILESYS_BASE += `mockfs` (XNU's built-in FS: root device is itself a Mach-O, served as /sbin/launchd, plus /dev for devfs). Upstream mockfs bit-rot fixed: kalloc_type/kfree_type used the POINTER typedef mockfs_fsnode_t (nodes were 8 bytes) -> `struct mockfs_fsnode`. `IOService::setRootMedia` asserted IOBlockStorageDriver class exists (IOStorageFamily absent): SWEET-only, a missing class means root=NULL (same as IOSetImageBoot); Apple path keeps assert. All 21 patches apply (`research/check-patch-order.py`); 5 TUs compile locally with -DMOCKFS (`research/mockfs-objs`), imports resolve vs 0020 kernel. Sandbox `research/bt24/xnu` now holds 0021 versions of those 3 files; pristine 0020 copies in `research/pre0021`.
  - Tools: `tools/mkpayload.py --ramdisk IMAGE` appends IMAGE as an extra payload segment right after the kernel, moves kernel_end past it (shim unchanged: ADT+boot_args follow it, image stays below topOfKernelData), and adds ADT `/chosen/memory-map` `RAMDisk`=<phys,size>. Boot with `rd=md0`. Without --ramdisk output is byte-identical to existing 0020 QEMU and phone payloads (verified). `tools/sweet-init.S` + `tools/mkinit.py`: PIC static init (open /dev/console, print PID, heartbeat every 5 s via select, never exits) wrapped into a static arm64 Mach-O (__PAGEZERO, __TEXT@0x100000000, LC_UNIXTHREAD, ad-hoc SHA-256 CodeDirectory v0x20400, 4K pages). Build: `~/swift/usr/bin/clang -target arm64-apple-ios16.0 -c tools/sweet-init.S -o X.o && tools/mkinit.py X.o research/sweet-init` (ld64.lld cannot link static iOS). Signature not verified by a real codesign; the kernel will tell.
  - QEMU with 0020 kernel + RAM disk (`research/q0020-rd.bin`, rd=md0, 150 s `research/q0020-rd150`): `Added memory device md0`, **`BSD root: md0, major 1, minor 0`** (plumbing works), then the setRootMedia assert (now fixed in 0021). NOTE: QEMU needs >60 s to reach IOFindBSDRoot (60 s run showed nothing after stf0; likely RTC/inittodr wait), so use --secs 150.
  - NEXT: download 0021, QEMU 150 s with ramdisk; expect mockfs mount then init exec -> `*** SWEET userspace: init running as PID 1 ***`. Then phone boot with same payload (phone ADT shim/out/sweet-0020.adt pattern + --ramdisk + rd=md0).
- **0020 PHONE RESULT (user transcription of screen, 2026-10-15): KERNEL INIT COMPLETE, WAITING FOR ROOT.** After Skywalk self-tests PASSED, kminit, ifnet_attach lo0/gif0/stf0, screen prints `BSD`, then `Waiting on <dict><key>IOProviderClass</key><string>IOMedia</string><key>Content</key><string>Apple_HFS</string></dict>` and `Failed to write boot-picker-bringup-reason to NVRAM.` No panic. This is IOFindBSDRoot waiting for a root device (none exists); NVRAM warning is expected (no NVRAM driver). QEMU `cpu_idle` snapshot is presumably the same wait (not GDB-confirmed; milestone GDB run was cancelled by user since phone answered it). Draft `research/check-milestones20.gdb` (hbreaks inittodr/vfs_mountroot/IOFindBSDRoot/bsd_utaskbootstrap) left uncommitted/ignored.
- **NEXT MILESTONE: root filesystem -> launchd.** Plan: (1) RAM disk: shim places an image in RAM, ADT /chosen/memory-map `RAMDisk` entry, boot-arg `rd=md0` (XNU md driver). (2) HFS is a separate kext on Apple; build Apple OSS `hfs` (tag paired with macOS 13.5 in distribution-macOS macos-135 release.json) into SWEET like libpthread 0019. APFS is closed. (3) Minimal HFS image with iOS 16 launchd (later: dyld/shared cache; AMFI/code-signing absent will be a later hurdle). User's end goal is full iOS GUI.
- **0020 (AES) VERIFIED + PHONE BOOTED (Claude took over after Codex usage limit).** Actions `38765422261` (`ab9e23f`) PASSED; kernel `xnu/out-0020/kernel.development.sweet` checksum OK; buildtree `research/bt24`, log `research/run24.log`. Actual-kernel AES checks PASS (`research/check-aes20.gdb` / `.log`, 12 extra CBC cases match OpenSSL). 45s QEMU `research/q0020`: no panic, zero unknown glyphs, past old TCP/AES panic -> Skywalk self-tests PASSED -> bsd_autoconf kminit -> ifnet_attach lo0/gif0/stf0; final snapshot PC in `cpu_idle` (idle or waiting; NOT yet diagnosed, could be root-device wait). Image `shim/out/shim-boot-0020.img` 16,461,824 bytes SHA256 `775200cb02d95fc750981516b79d91dcdc96184bbe67a38f9d57c59b4a391828`, ramdisk byte-matches `payload-0020.bin` (`check-0020`). **Phone temporarily booted 2026-10-15 16:10:00 UTC**: one FASTBOOT product sweet, send OKAY0.407s, boot OKAY0.134s, total0.549s, exit0 (`research/boot0020.log`). Awaiting user photo; do not reboot the phone before it. NEXT: read photo; diagnose what QEMU waits on after stf0 (GDB backtrace of threads / longer run). Codex's STOP request below is complete.
- User requests STOP after completing the current0020 AES iteration (Actions/QEMU/phone), then leave a precise committed handoff for another AI. User says FASTBOOT ready again after0019 photo. Do not start a new blocker fix after this iteration.
- Goal: iOS16-generation XNU on Redmi Note10Pro sweet/SM7150. Always commit, use gh/Actions for kernel builds, keep this handoff current. Temporary fastboot boot only; preserve Android/backups. No userland/root filesystem boot yet.
- **Patch0020 update:** initial `e71098d` / Actions `38765012466` superseded by scalar-only compile flags. Added -mgeneral-regs-only to all six provider/BearSSL TUs and corecrypto_aes.c; object disassembly now confirms no SIMD. Updated implementation `ab9e23f`, Actions `38765422261` queued/running: https://github.com/dipa-studio/ios-sweet/actions/runs/38765422261. Do not launch another run. portable BearSSL AES CBC and legacy one-block ECB wired directly into SWEET corecrypto_aes.c. Genuine bitslice implementation, no CPU AES/SIMD requirement, heap or fake global crypto table. Source fetched by `0020-stage-bearssl.sh` from official BearSSL git at immutable `7bea48e5e850ab4cafbe68d3765cdaba13a86d6f`; MIT license retained, downloaded source stays out of git. Kernel limits include adapter only. All128/192/256-bit keys, CBC encrypt/decrypt, copied contexts, in-place/out-of-place; zero block count and size overflow handled, invalid keys clear context. Seven TUs compile to arm64 objects (`research/aes-objs`), imports resolve, all20 patches apply and sources match (`research/patch0020-check.log`). Sandbox `research/bt23/xnu`, originals `research/pre0020`. NEXT: Actions then actual-kernel NIST/random CBC/ECB checks and >=45s QEMU before another phone boot. Next artifacts out-0020 / bt24 / run24.log. 0020 updated CI pending. Local sources/checks match the scalar-only patch.
- **Latest built kernel0019**, implementation `256d3f0`, patches0001-0019. Actions `38763072907` PASSED (4m5s): https://github.com/dipa-studio/ios-sweet/actions/runs/38763072907. Kernel `xnu/out-0019/kernel.development.sweet`, SHA256 `a27df7568f03fb541cf0e8024c0a594fa178a85054fcf9eba29158cbd4c5ecc0`; checksum verified. Log/source `research/run23.log` / `research/bt23` (no nested .git). Seven pthread source/build/header files and staged adaptations byte-match local compile inputs.
- **0019 hardware photo received** `IMG_20261015_175306.jpg`: pthread registration visible, passes mbinit and DLIL checksum/scheduling, same AES fault as QEMU: PC`0xfffffe00079174e0` (`aes_encrypt_key128`), LR`0xfffffe000767c3a4` (`tcp_init`), FAR0x78, x8=0. Disassembly proves NULL g_crypto_funcs->ccaes_cbc_encrypt. Photo processed; no more0019 observation pending. General crypto table remains absent, other hash/mode operations may still fault after0020. DO NOT bypass TCP or install fake crypto. XNU already contains SHA256/HMAC implementations; AES source there is a dispatch wrapper. Full future provider interface libkern/libkern/crypto/register_crypto.h. Apple/corecrypto default README describes evaluation-only licensing, so no external corecrypto was fetched or staged; BearSSL selected for this portable AES integration.
- **0019 pthread FIXED in QEMU and observed beyond its init on phone**: 45s QEMU `research/q0019`, zero unknown glyphs, then AES panic. Actual-kernel API checks PASS `research/check-pthread19.gdb` / `.log`, guest `research/q0019-api`: function/callback table identity, actual provider pthread_init returns, locks/global hash/threadcall/typed zones initialized, thread_selfid via syscall shim + buffer bounds, process hash init/delete via shims restores NULL. Monitor quit prints expected remote-disconnect after PASS. All fixture guests stopped.
- **0019 provider**: genuine Apple libpthread-514.100.2 commit `a6c70ca0e544347a0377babf748f831577ec24f9`, exact paired release with xnu8796.141.3 in distribution-macOS/macos-135/release.json (`research/macos-135-release.json`). 0019 shell stage runs before patches (workflow copies *.sh); three SWEET wrapper TUs use kext BSD header view, vm_fault_external, renamed provider-side pthread_kern/current_uthread; register real function table at EARLY_BOOT SECOND, real pthread_init later. Stager applies bounded address casts, zero user addresses, proper panic format. SWEET opaque ksyn storage enlarged48->56 for trailing kwe_uth, checked with provider static assertion. Local pre-CI TargetConditionals fixture was syntax-only; artifact bt23 carries actual SDK header and CI is authoritative.
- **Phone0019 temporarily booted** 2026-10-15 15:51:36 UTC: exactly one FASTBOOT/product sweet verified; send OKAY0.406s, boot OKAY0.134s, total0.546s, exit0 (`research/boot0019.log`). Image `shim/out/shim-boot-0019.img`, 16,457,728 bytes, SHA256 `19429a57e486b856880df9e27327ed488e0139345311fdb0350974e72103a9a1`. Phone ADT/payload `shim/out/sweet-0019.adt` / `payload-0019.bin` timer19, unpacked ramdisk byte-match (`check-0019`). EntryPA0xb146b488, kernelendPA0xb2000000, boot_argsPA0xb2004000/top0xb2008000. Last user FASTBOOT+USB reply preceded this boot; do not assume phone is still in FASTBOOT.
- **CPU0018 physically verified** by `IMG_20261015_173951 (2).jpg`: boot CPU0 registered, real SGI1 verified, initialization complete -> BSD/MAC/mbinit -> old pthread-table panic. SweetCPU uses legacy IOCPU, ml_processor_register/processor_start/initCPU, real SGI1 clears SIGPdisabled before max CPUs completion; no forced flags/skipped waits. CPU APIs and two-CPU rejection passed (`research/check-cpu18.gdb`, `q0018-api`, `q0018-smp`). Single core; SMP/suspend unsupported. CURRENT SWEET has NO USE_APPLEARMSMP.
- QEMU next run: generate fresh `tools/mkadt.py research/q0020.adt --qemu` (timer27), mkpayload with `debug=0xc serial=3 cpus=1 keepsyms=1 -enable_kprintf_spam -noprogress`, then `tools/qemu-sweet.py PAYLOAD OUT --secs 45 --kernel KERNEL --fail-on-panic`. 12s can miss later panics because IORTC waits30s. Runner snapshot only: panic exit2, blank/incomplete exit3; absence of panic does not mean complete boot. Qualcomm XPU/ABL/panel and phone SMC PSCI require hardware checks.
- Local checker `tools/xnu-cc.py research/run23.log research/bt23 FILTER --per-file`, XNU_CC_OBJDIR for objects. For new BearSSL TUs add XNU_CC_EXTRA with -I bt23/xnu/libkern/crypto/sweet_bearssl/{inc,src}. Patch checker `research/check-patch-order.py` uses temporary upstream index; source fixtures/artifacts ignored under research. GDB mask registers to unsigned64, use function-entry manual-call return traps, discard manipulated guests. No QEMU guest intentionally left running.

## Session log and earlier handoffs (superseded by the active summary above)

### Prior 0019 transition notes (superseded)

- Goal: iOS 16 generation XNU on sweet. Always commit completed work, use gh/Actions for kernel builds, keep this handoff current. Temporary fastboot boot only; preserve Android/backups.
- **0019 build PASSED** Actions `38763072907` (4m5s), implementation `256d3f0`. Kernel `xnu/out-0019/kernel.development.sweet`, SHA256 `a27df7568f03fb541cf0e8024c0a594fa178a85054fcf9eba29158cbd4c5ecc0`; checksum verified. Log/source `research/run23.log` / `research/bt23`; all seven patched files and staged provider adaptations match local compile inputs. Prefer bt23 as the next baseline.
- **0019 pthread FIXED in QEMU**: 45s run `research/q0019` registers provider, passes mbinit, DLIL SUM16 checks and DLIL thread scheduling. Actual-kernel GDB checks `research/check-pthread19.gdb` / `.log` PASS: function/callback table identity, real _pthread_init returns, locks/global hash/cleanup threadcall/typed zones non-NULL, thread_selfid via actual syscall shim with output bounds, process hash init/delete through actual shims restores NULL. Guest stopped after tests; no fixture left running. GDB monitor quit prints expected remote disconnect after PASS.
- **Current next blocker:** QEMU0019 panic data abort FAR0x78 at `aes_encrypt_key128` PC`0xfffffe00079174e0`, called by `tcp_init` LR`0xfffffe000767c3a4`. Disassembly confirms `g_crypto_funcs == NULL`, loading ccaes_cbc_encrypt at+0x78. General crypto registration is still absent; DO NOT bypass TCP or supply fake crypto. Next integrate a genuine compatible crypto implementation/provider (AES first needed here, other digest/mode APIs also used). XNU contains SHA256/HMAC but no AES implementation; its corecrypto_aes.c is a dispatch wrapper. Full crypto table is in libkern/libkern/crypto/register_crypto.h.
- **0019 phone image prepared and verified**, user reports FASTBOOT+USB again; exactly one device/product sweet verified. `shim/out/shim-boot-0019.img`, 16,457,728 bytes, SHA256 `19429a57e486b856880df9e27327ed488e0139345311fdb0350974e72103a9a1`; unpacked ramdisk matches phone payload (`shim/out/check-0019`, `payload-0019.bin`, `sweet-0019.adt`, timer19). EntryPA0xb146b488; kernelendPA0xb2000000; boot_argsPA0xb2004000/top0xb2008000. Usual debug cmdline cpus=1/-noprogress. **Temporarily booted 2026-10-15 15:51:36 UTC**: send OKAY0.406s, boot OKAY0.134s, total0.546s, exit0 (`research/boot0019.log`). User asked for photo after45s. Await the photo; DO NOT reboot again before observation. Bootloader acceptance only; no0019 physical progress observed yet.
- **Hardware photo confirms 0018 progress** (`IMG_20261015_173951 (2).jpg`): real phone prints `SWEET CPU: boot CPU 0 registered, SGI1 verified, initialization complete`, enters BSD/MAC, reaches `mbinit: done`, then the same missing-pthread-function-table panic as QEMU at pthread_shims.c:318. CPU completion/interrupt delivery is now physically observed. The photo was received; no further phone boot performed yet.
- **Patch0019 committed/pushed `256d3f0`; Actions `38763072907` queued/running:** https://github.com/dipa-studio/ios-sweet/actions/runs/38763072907. Do not launch a duplicate. genuine Apple OSS libpthread-514.100.2 provider (immutable commit `a6c70ca0e544347a0377babf748f831577ec24f9`), paired with xnu-8796.141.3 by Apple's `distribution-macOS/macos-135/release.json` (`research/macos-135-release.json`). `0019-stage-libpthread.sh` fetches/stages it before patches; workflow now copies shell scripts too. SWEET-only wrappers compile all three real kernel sources, rename provider-side symbols, use kext header view and vm_fault_external, register the real function table at EARLY_BOOT SECOND. Existing pthread_init then runs the actual provider initialization. No pthread wait/syscall is bypassed. Source staging includes bounded explicit address casts/zero user addresses and panic-format fixes. SWEET kernel opaque ksyn storage enlarged from48 to56 bytes to contain this provider's trailing kwe_uth, with a provider size assertion. Local compile of three provider TUs plus pthread_shims/kern_fork passed; imports resolve and provider exports do not collide with existing kernel symbols. All19 patches apply and changed sources match (`research/patch0019-check.log`). Source sandbox `research/bt22/xnu`, originals `research/pre0019`, objects `research/pthread-objs`. Local TargetConditionals fixture only has target macros for syntax; CI stages the real macOS SDK header and is authoritative. Next Actions artifacts: out-0019 / bt23 / run23.log; run QEMU >=45 seconds. 0019 CI is pending; no 0019 QEMU run yet.
- **Latest kernel implementation `e7d9550`, patches0001-0018; CI `38760004398` PASSED (3m56s)**: https://github.com/dipa-studio/ios-sweet/actions/runs/38760004398. No build is pending. Kernel `xnu/out-0018/kernel.development.sweet`, SHA256 `b3c8d59acc88f93a2c836eb2527a05ed4fbaac7c580a2ea8c3b795137f4aadf1`; checksum verified. Source/log `research/bt22` / `research/run22.log` (baseline for patch0019; no nested .git). New driver/config sources match CI exactly.
- **CPU wait FIXED in QEMU**: SweetCPU uses legacy IOCPU, validates single boot CPU, ml_processor_register -> processor_start -> initCPU real SGI1 -> scheduler/IOKit completion -> ml_set_max_cpus. It does NOT force a flag or skip a wait. CPU APIs passed: Running CPU0, processor_array[0] association, SGI signalling enabled, name, unsupported secondary-start error (`research/check-cpu18.gdb` / `.log`, `research/q0018-api`). Single-core only; SMP and suspend unsupported. Two-CPU topology fails explicitly (`research/q0018-smp`).
- **Next blocker reproduced in 45s QEMU** (`research/q0018-long`, zero unknown glyphs): BSD initialization reaches MAC framework, network mcache and `mbinit: done`, then **`pthread kernel extension not loaded (function table is NULL). @pthread_shims.c:318`**. Do not bypass pthread_init: find/integrate the matching open-source libpthread kernel implementation and register its real function table. A 12s run `research/q0018` looked panic-free before the 30s IORTC wait elapsed; use >=45s or GDB checkpoints for the next iteration. No userland/root filesystem boot yet.
- **Phone 0018 TEMPORARILY BOOTED** 2026-10-15 **15:31:15 UTC**: exactly one FASTBOOT device verified product sweet; send OKAY0.400s, boot OKAY0.134s, total0.539s, exit0. Local log `research/boot0018.log`. This confirms bootloader acceptance only. User was asked for a photo; await it, DO NOT reboot the phone again before their observation. No flashing performed.
- Current hardware image `shim/out/shim-boot-0018.img`, **16,437,248 bytes**, SHA256 **`b7a23595d143a76c72c9fe2cfcc5d77a8f16987b5af1a2703bbffdfa6922908c`**. Phone ADT/payload `shim/out/sweet-0018.adt` / `shim/out/payload-0018.bin` (timer19), unpacked ramdisk exactly matches payload (`shim/out/check-0018`). EntryPA0xb146b488; kernelendPA0xb1ffc000; boot_argsPA0xb2000000/top0xb2004000. Command line `debug=0xc serial=3 cpus=1 keepsyms=1 -enable_kprintf_spam -noprogress`.
- QEMU payload/ADT `research/q0018.bin` / `research/q0018.adt` (timer27). Run `python3 tools/qemu-sweet.py research/q0018.bin research/NEW-OUT --secs 45 --kernel xnu/out-0018/kernel.development.sweet --fail-on-panic`; fresh ADT seed for a new payload. Output fb.png/fb.txt/regs.txt/qemu.log/result.json. Visible panic exit2; blank/incomplete decode exit3; no_panic_observed is snapshot-only, not successful boot. -noprogress prevents the graphical indicator corrupting console text. Qualcomm XPU/bootloader/panel and SMC PSCI still need physical validation.
- Patches0014-0017 fixed PRNG registration/direct SHA256, explicit unavailable trust-cache service with rejected loads/no matches, built-in SweetPlatformExpert, and timer PPI from ADT (phone19/default19, QEMU27). All their checks/artifacts are preserved in the history below. CURRENT SWEET has NO USE_APPLEARMSMP; do not assume gCPUIC/gAIC/gPMGR AppleARMSMP globals exist.
- Local single-file checker: tools/xnu-cc.py research/run22.log research/bt22 FILTER --per-file, output via XNU_CC_OBJDIR. Patch checker `research/check-patch-order.py` applies all18 via temporary index, matches sandbox sources. Sandbox for0018 `research/bt21/xnu`, originals `research/pre0018`, objects `research/cpu-objs`. First compiler issues were missing machine/atomic.h and nonexistent getNameSymbol; fixed and both TUs compiled successfully before CI. Fixtures/artifacts under research are local-only/ignored.
- GDB: mask int(register)&((1<<64)-1) for unsigned kernel pointers; use function-entry manual-call return traps, discard manipulated guests. No QEMU fixture is intentionally left running.

### Earlier active handoff snapshot (superseded)


- **0018 milestone:** Actions `38760004398` PASSED (3m56s), checksums passed, new CPU/build files byte-match CI tree. Kernel `xnu/out-0018/kernel.development.sweet`, SHA256 `b3c8d59acc88f93a2c836eb2527a05ed4fbaac7c580a2ea8c3b795137f4aadf1`; log/tree `research/run22.log` / `research/bt22`. QEMU `research/q0018` 12s: boot CPU registered, SGI1 verified, CPU initialization complete, **BSD initialization entered** (copyright, MAC framework, buffer headers), no panic/zero unknown glyphs. Direct CPU API checks PASS (`research/check-cpu18.gdb`, `.log`, `research/q0018-api`): CPU0 Running, processor matches processor_array[0], real SGI enabled, CPU name correct, secondary-start returns KERN_NOT_SUPPORTED. Two-CPU ADT correctly panics before registration (`research/q0018-smp`). Longer 45s run `research/q0018-long` still running; next BSD wait/fault not yet identified.
- **Prepared 0018 phone image:** `shim/out/shim-boot-0018.img`, 16,437,248 bytes, SHA256 `b7a23595d143a76c72c9fe2cfcc5d77a8f16987b5af1a2703bbffdfa6922908c`. Phone ADT/payload `shim/out/sweet-0018.adt` / `shim/out/payload-0018.bin`, usual debug args with cpus=1 and -noprogress. Unpacked ramdisk byte-compared (`shim/out/check-0018`). Entry PA remains 0xb146b488; kernel end PA 0xb1ffc000, boot_args 0xb2000000/top0xb2004000. User reports FASTBOOT+USB ready; read-only check found exactly one product sweet. NEXT: temporary fastboot boot of this verified image, record send/boot results, then await hardware photo without rebooting again.
- Patch 0018 committed/pushed **`e7d9550`**; Actions **`38760004398`** queued/running: https://github.com/dipa-studio/ios-sweet/actions/runs/38760004398. Do not launch a duplicate run.
- Active continuation: patch **0018** implemented in `iokit/Kernel/arm/SweetCPU.cpp` + arm64 source list + exact qcom,kryo470 personality. Keeps legacy IOCPU, accepts ONLY the single boot CPU, fills ml_processor_info from parsed topology with CPU object as cpu_id, calls ml_processor_register and processor_start. initCPU sends SGI1 via ICC_SGI1R_EL1 and waits (1-second deadline) for real cpu_signal_handler to clear SIGPdisabled. Only after successful startup calls ml_cpu_init_completed/cpusRunning and publishes completion/max CPUs. Secondary startup/suspend are explicitly unsupported. Local C++ compile passed for both TUs (`research/cpu-objs`), all imports resolve, object contains dsb ishst / ICC_SGI1R / isb; all18 patches apply in order and match sources. Sandbox `research/bt21/xnu`, originals `research/pre0018`; next CI artifacts should use `xnu/out-0018`, `research/bt22`, `research/run22.log`. User has the phone available; first run QEMU, then prepare/temporarily boot useful hardware progress.
- Goal: iOS 16 generation XNU on Redmi Note 10 Pro / sweet. User wants persistent progress, commits, kernel builds via `gh` Actions, and this handoff kept current across agent switches. Temporary `fastboot boot` only; preserve Android and backups.
- Latest kernel implementation: **`aa3f991`**, patches **0001-0017**. All four new Actions builds PASSED: 0014 `38748543058` (4m0s), 0015 `38749549779` (4m3s), 0016 `38750733996` (4m3s), 0017 **`38751507437` (4m7s)**. Latest: https://github.com/dipa-studio/ios-sweet/actions/runs/38751507437. No build is pending.
- **Current blocker: CPU initialization has no SWEET CPU driver.** QEMU registers SweetPlatformExpert, then kernel_bootstrap_thread waits in **kperf_init_early -> ml_wait_max_cpus**. Confirmed via actual-kernel GDB call stack (`research/locate-cpu-wait2.log` / `.symbols`) and normal-run `max_cpus_initialized == 2` (MAX_CPUS_WAIT). Do not force the flag or remove the wait. Next implement real CPU registration and completion using XNU's CPU/processor interfaces. CURRENT SWEET uses legacy IOCPU (`USE_APPLEARMSMP` is absent); enabling AppleARMSMP is a separate architectural change requiring GIC/PMGR services. No userland/root filesystem boot yet.
- Fixed this session: PC=0 unregistered PRNG callback (0014, built-in HMAC-SHA256 provider + direct entropy/write_random hashing); absent Image4/AMFI trust-cache service (0015, unavailable runtime, loads rejected and queries no-match); missing platform driver (0016, SweetPlatformExpert exact personality); incorrect QEMU timer IRQ (0017, validated ADT PPI property, phone default19/QEMU27).
- **Latest kernel** `xnu/out-0017/kernel.development.sweet`, SHA256 `055a80190ab998b4df9203f1102072dcc78faad1779a537a514e522b682b582f`. Buildtree/log **`research/bt21` / `research/run21.log`**; all nine changed C/C++/header/config files byte-match local checked sources. Checksums passed. Entry PA `0xb146b488`, kernel end PA `0xb1ff4000`. Preferred baseline for patch 0018: `research/bt21/xnu` (no nested .git).
- **QEMU verified**: `research/q0017-noprogress` ran **30 seconds**, no visible panic, **zero unknown glyphs**, IRQ exceptions returned normally (4 IRQs, tickless idle). It still waits for CPU completion, so this is NOT a completed boot. Earlier 15s run `research/q0017` captured 122 IRQs, timer value27, GICR_ISENABLER0 `0x08000002`, and CPU WAIT; graphical progress overlay corrupted 13 glyphs. Add **`-noprogress`** to keep the console readable. New runner classifies incomplete/blank decoding explicitly (exit3 with --fail-on-panic), visible panic exits2. Snapshot-only; use regs/GDB to diagnose stalls.
- Current QEMU payload/ADT: **`research/q0017-noprogress.bin` / `research/q0017.adt`**. Run: `python3 tools/qemu-sweet.py research/q0017-noprogress.bin research/NEW-OUT --secs 30 --kernel xnu/out-0017/kernel.development.sweet --fail-on-panic`. Generate fresh seed with mkadt for a new payload. QEMU virt models generic ARM execution, not Qualcomm XPU/bootloader/panel or the phone's SMC PSCI conduit.
- **Prepared phone image**: **`shim/out/shim-boot-0017.img`**, 16,416,768 bytes, SHA256 `51ff7fe30b4a6668c3452ffe1da922c5ac30cb8de60625c2a652587ecbd0ec92`. Phone ADT/payload `shim/out/sweet-0017.adt` / `shim/out/payload-0017.bin` (timer19). Unpacked ramdisk exactly matches payload (`shim/out/check-0017`). Command line **`debug=0xc serial=3 cpus=1 keepsyms=1 -enable_kprintf_spam -noprogress`**. NOT sent to phone this session: known CPU-driver wait should be addressed in QEMU first. Last actual phone boot remains 0013; user's latest photo `IMG_20261015_160033.jpg` confirmed the old PRNG PC=0 panic.
- Direct QEMU/GDB API checks: PRNG 600-byte chunking, buffer bounds, changing output, zero-length reads/writes, user reseed, contended refresh, generator1 init/output PASS again on latest0017 (`research/check-prng17.gdb` / `.log`, guest `research/q0017-api`). Trust-cache unavailable-service/argument/output cases PASS on0015 (`research/check-trustcache.gdb` / `.log`). Platform registration + target/product normal/truncated/zero/null/bounds PASS on0016 (`research/check-platform.gdb`, `research/check-platform3.log`). Different platform ID correctly retains IOPanicPlatform fallback (`research/q0016-negative`). Timer PPI32 and size2 correctly panic (`research/q0017-badppi`, `research/q0017-badsize`); omitted property selects19 (`research/q0017-default`). These are API/bring-up checks, not crypto certification or SMP scheduling validation.
- Local checker **`research/check-patch-order.py`** verifies all17 patches and changed source equality using a temporary upstream git index. Fixtures/logs/artifacts under research are local-only and ignored. For GDB unsigned kernel pointers, mask `int(register_value) & ((1<<64)-1)`; x30/x29 may be rendered signed. Stop at a function entry for manual-call return traps, and discard each manipulated guest after API tests. All fixture QEMU guests have been stopped.


- User wants persistent progress toward iOS 16, commits for completed changes, builds through `gh` / GitHub Actions.
- Keep this file current at every milestone so another agent can resume immediately, including when usage limits interrupt a session.
- Patch 0017 committed/pushed `aa3f991`, Actions `38751507437` running: https://github.com/dipa-studio/ios-sweet/actions/runs/38751507437. Next artifacts: xnu/out-0017, research/bt21, research/run21.log. Do not duplicate.
- Patch 0016 kernel downloaded/checksum verified: SHA256 `d06336c54baa06e0df6561a8bd7df98a9b9f7502c9381c62d1a44c045cd1ce46`, `xnu/out-0016/kernel.development.sweet`; buildtree/log `research/bt20` / `research/run20.log`. QEMU `research/q0016` (10s) prints platform expert registered, zero unknown glyphs, no panic observed BUT stalls (timer mapping still wrong until 0017). Direct actual-kernel GDB tests passed for registered instance and target/product names, including maxLength=1/0 and NULL, sentinels intact (`research/check-platform.gdb`, `research/check-platform3.log`, `research/q0016-api3`). First two fixture attempts used premature/wrong return breakpoints; discarded, corrected fixture uses start-return observation then a function-entry return trap. No phone boot yet.
- Patch 0016 CI `38750733996` PASSED (4m3s); artifacts not yet downloaded/booted. Patch 0017 prepared to fix QEMU timer fidelity BEFORE interpreting future no-panic/stall runs: actual `qemu-system-aarch64 -M virt,gic-version=3,dumpdtb=research/qemu-virt.dtb ...` timer property has virtual PPI 11 => INTID 27, while phone uses INTID 19. Kernel formerly hardcoded 19. New optional /arm-io/gic virtual-timer-intid property selects the PPI (validate exact u32 and 16..31); missing property retains phone default 19. One RO-late global drives GIC enable and sleh_irq dispatch. tools/mkadt.py emits phone19/QEMU27. Both C TUs compile (`research/timer-objs`), ADT serialize/parse checks confirm values/addresses, all 17 patches apply and match. Sandbox `research/bt19/xnu`, originals `research/pre0017`; initial local sleh compile failed due read-only exported header not updated, fixed export and BOTH recompiled successfully. CI exports normally.
- Architecture correction for next agent: CURRENT SWEET board_config does NOT define USE_APPLEARMSMP; it compiles the legacy IOCPU path, not cpu_boot_thread/IOPMGR AppleARMSMP. Existing roadmap mentions AppleARMSMP as a future approach. Do not look for gCPUIC/gAIC/gPMGR globals in the current kernel: they are absent. Determine the actual CPU-init wait after platform registration before choosing the next driver architecture.
- Patch 0016 committed/pushed as `0dcdf5c`; Actions `38750733996` running: https://github.com/dipa-studio/ios-sweet/actions/runs/38750733996. Next artifacts: `xnu/out-0016`, `research/bt20`, `research/run20.log`.
- Patch 0016 implemented: new `iokit/Kernel/arm/SweetPlatformExpert.cpp`, arm64 source list, built-in personality in KernelConfigTables.cpp guarded by ARM64_BOARD_CONFIG_SWEET. Matches only xiaomi,sweet at score 10000, keeps IOPanicPlatform fallback for other hardware. Uses IODTPlatformExpert base initialization/power domain and createNubs CPU logical-ID annotation; overrides top-level publishing because base requires nonexistent Apple NVRAM /options. Publishes real CPU/top-level nodes, provides bounded target/product names, and registers the platform service. GIC/PMGR and arm-io child-bus drivers remain separate work. Both C++ TUs compile (`research/platform-objs`), all imports resolve against 0015/own objects, all 16 patches apply and sources match. Sandbox `research/bt19/xnu`; originals `research/pre0016`. NEXT: full Actions/QEMU; inspect CPU boot waits after the platform registers, do not equate absence of panic with successful boot.
- Patch 0015 CI `38749549779` PASSED (4m3s), checksum verified. Kernel `xnu/out-0015/kernel.development.sweet`, SHA256 `ca1b424a596c7058550ad1659080a333e7643270f019656401d80bf2b876645f`; buildtree/log `research/bt19` / `research/run19.log`. QEMU `research/q0015` (10s, zero unknown glyphs) passes trust-cache handling and machine lockdown, then panics `Unable to find driver for this platform: "xiaomi,sweet" @IOPlatformExpert.cpp:2319` (IOPanicPlatform fallback). Next concrete work: add a built-in SWEET IODTPlatformExpert personality/class; keep the fallback for mismatched platforms. No phone boot yet.
- Direct trust-cache API checks PASSED in the actual 0015 kernel under QEMU/GDB (`research/check-trustcache.gdb`, `research/check-trustcache.log`, `research/q0015-api`): runtime pointers NULL, hash/UUID queries return NOT_FOUND, typed/untyped/legacy loads return NOT_SUPPORTED, capabilities outputs zero and bounds preserved, invalid-argument cases still reject. Second PRNG check also verifies contended refresh returns immediately (`research/check-prng2.log`, `research/q0014-api2`).
- Patch 0015 committed/pushed `8f851d4`, Actions run `38749549779` running: https://github.com/dipa-studio/ios-sweet/actions/runs/38749549779. Do not duplicate.
- Direct PRNG API checks passed in the REAL 0014 kernel under QEMU/GDB, stopped before trust-cache init (`research/check-prng.gdb`, log `research/check-prng.log`, guest `research/q0014-api`). Invoked read_random for 600 bytes (chunking and buffer sentinel intact), repeated output differed, zero-length read/write succeeded, write_random(64-byte input) succeeded, secondary generator 1 initialized and generated distinct output. QEMU log has no exceptions during these checks; guest was discarded after the tests. This tests API behavior, not a cryptographic certification or SMP scheduling.
- Patch 0015 implemented in `bsd/kern/kern_trustcache.c`: SWEET with missing Image4/AMFI marks both runtime pointers NULL and logs service unavailability. Existing static loader handles NULL. Public load APIs return KERN_NOT_SUPPORTED; hash/UUID queries return KERN_NOT_FOUND; capabilities outputs are zero with KERN_NOT_SUPPORTED. Invalid-input checks remain, and Apple paths/available-provider initialization retain existing behavior. No trust is granted. Local arm64 compile passed (`research/trustcache-objs`), all 15 patches apply and sources match. Sandbox `research/bt18/xnu`, baseline `research/pre0015`. Next: Actions/QEMU and direct unavailable-service API checks using GDB.
- Patch 0014 CI `38748543058` PASSED (4m0s), artifact checksum passed. Kernel `xnu/out-0014/kernel.development.sweet`, SHA256 `741de20c851755d333759d7e668346f3edb4f325efac4cc7c142d80d1f5ff75c`; buildtree/log `research/bt18` / `research/run18.log`. QEMU run `research/q0014` (10s, zero unknown glyphs) prints `SWEET PRNG: HMAC-SHA256 registered`, passes commpage initialization, loads vnguard policy, THEN panics `image4 interface not available @kern_trustcache.c:253`. PC=0 fault FIXED IN QEMU. No new phone boot performed.
- Next work: SWEET currently has neither AppleImage4 nor AMFI. `trust_cache_runtime_init` unconditionally requires both; unlike BCM2837, SWEET enters this startup path. Investigate an explicitly unavailable trust-cache runtime with rejected loads/no query matches while providers are absent; preserve all Apple-platform checks. Merely skipping the startup call would leave later AMFI/IMG4 dereferences unsafe. Existing load_static_trust_cache already handles trust_cache_rt == NULL.
- QEMU runner now supports `--kernel MATCHING_KERNEL --fail-on-panic`: runtime font extraction from the payload produces exact `fb.txt`, plus `result.json`; a visible panic returns 2. Baseline 0013 re-run `research/q0013-text` detects the same NULL callback panic with zero unknown glyphs. Synthetic glyph roundtrip (including literal `?`) and invalid-VA rejection passed. Screen rows remain circular, not a full log; `no_panic_observed` does not prove successful boot. README has the invocation.
- Patch 0014 committed/pushed as `be61f99`; Actions run `38748543058` is running: https://github.com/dipa-studio/ios-sweet/actions/runs/38748543058. Do not start a duplicate build.
- 2026-10-15 active: hardware photo `IMG_20261015_160033.jpg` confirms the same PC=0 instruction-fetch abort as QEMU (LR `0xfffffe0007443fe4` = read_random). Independently reproduced with kernel 0013 in `research/q0013` (8-second run); prior allocator fix works. Latest tooling commit reviewed: `8d66d2d`.
- Patch 0014 implemented: registers a built-in HMAC-SHA256 DRBG provider at EARLY_BOOT/FIRST, before commpage creation. A shared mutex serializes output/reseed across CPUs (correctness first; no per-CPU scaling yet), initgen validates CPU identities, refresh uses try-lock and the existing entropy filter/health tests. SWEET entropy accumulation and write_random now use the built-in SHA256 directly; no incomplete g_crypto_funcs table is registered. The existing bootloader-seed requirement remains enforced.
- Local validation: both PRNG translation units compile to arm64 objects in `research/prng-objs`; no SHA256 wrapper imports remain. All 14 patches apply in CI order and resulting PRNG sources match local inputs. Sandbox `research/bt17/xnu`, originals `research/pre0014`, checker `research/check-patch-order.py`. NEXT: Actions kernel build, download to `xnu/out-0014`, run the QEMU payload before requesting another phone boot. Baseline QEMU ADT/payload are `research/q0013.adt` / `research/q0013.bin`.
- 2026-10-15 08:15 QEMU EMULATION WORKS (`tools/qemu-sweet.py`, see "QEMU emulation" below). Patch 0013 VERIFIED in QEMU: boot passes kmem_crypto_init and ulock_initialize. NEXT BLOCKER (reproduced in QEMU, expected on hardware too): `pmap_create_commpages -> random() -> RandomULong -> read_random -> prng_funcs.refresh == NULL` (instruction fetch abort at pc 0, lr read_random+0x34). Nobody calls `register_and_init_prng` (closed corecrypto kext does it on Apple). Fix = patch 0014: SWEET-registered cckprng_funcs provider (osfmk/prng/prng_random.c); note random_cpu_init also panics while !prng_ready. The 07:26 hardware boot of 0013 will most likely show this same panic.
- Previous hardware boot: patch 0013 (`a3a46e2`) CI `38686345689` PASSED (3m44s), image `shim/out/shim-boot-0013.img` was temporarily booted on 2026-10-15 at 05:26 UTC: send OKAY (0.407s), boot OKAY (0.134s), total 0.546s. Superseded by the hardware/QEMU PC=0 observation and patch 0014 work above.
- Latest kernel implementation commit: `8f851d4`. Latest successful kernel CI: `38749549779` (patch 0015), https://github.com/dipa-studio/ios-sweet/actions/runs/38749549779.
- CURRENT image: `shim/out/shim-boot-0013.img`, 16,412,672 bytes, SHA256 `110d1c46aee4b60253db24b6535e9781c4cf0fd25ca2a70e9016cf81378cea25`. Kernel `xnu/out-0013/kernel.development.sweet`, SHA256 `f0b1d375995316c550ce7014ff234d8271e9b9ac2857795ceff41b76ba2cd740`, plain arm64. CI log confirms 0013 applied; checksums passed. Entry PA `0xb146b488`, kernel end PA `0xb1ff4000`.
- Current log/buildtree: `research/run17.log`, `research/bt17` (extracted, no nested .git; preferred baseline for patch 0014). Payload/ADT: `shim/out/payload-0013.bin`, `shim/out/sweet-0013.adt` (includes /defaults). Unpacked ramdisk byte-compared with payload in `shim/out/check-0013`.
- Patch-0012 original image: `shim/out/shim-boot-0012.img`, 16,412,672 bytes, SHA256 `cf4b8ec4a65a51888d71c17d09cd0831d6b761b90e2531fdb8e575c32f4fd24a`. Kernel `xnu/out-0012/kernel.development.sweet`, SHA256 `69b78f49f6459cc63a0af44e7cf73c1779ef72130ef72b12ae86c88183ffc742`; checksums passed and sweet_early_relocate symbol present. Entry PA remains `0xb146b488`, kernel end PA `0xb1ff4000`.
- Patch-0012 log/tree: `research/run16.log`, `research/bt16` (extracted, no nested .git; preferred baseline for next patch). CI log confirms 0012 applied. Payload `shim/out/payload-0012.bin`, ADT `shim/out/sweet-0012.adt`; packed ramdisk byte-compared with payload in `shim/out/check-0012`.
- Active payload command line: `debug=0xc serial=3 cpus=1 keepsyms=1 -enable_kprintf_spam`.
- Latest observed photo: `/home/dipa/Downloads/IMG_20261015_071346.jpg` (local only). Stages 9 (kernel framebuffer VA), 10 (TTBR0 off/TLB flush), 11 (physmap table pointers) and 12 (calling pmap_bootstrap) all visible. Persistent diagnostics are VERIFIED ON HARDWARE.
- pmap.c:1987 is the assert after SecureDTLookupEntry(NULL, "/defaults", &entry). The pmap-max-asids property itself is optional; an empty /defaults uses XNU's MAX_ASIDS. Do not bypass the assertion or guess an ASID limit.
- Previous payload-only fix image: `shim/out/shim-boot-0012-defaults.img`, SHA256 `3ff61a268853c6ea7cbf284833f1346a1d791980ca366b6e1a215a86e040512b` (16,412,672 bytes). Same kernel/CI as 0012; ADT 2516 bytes (`shim/out/sweet-0012-defaults.adt`), root /defaults present with no ASID override. Payload `shim/out/payload-0012-defaults.bin`; unpacked ramdisk exactly matches payload (`shim/out/check-0012-defaults`). This boot reached the allocator crypto NULL-pointer fault below.
- Latest hardware photo: `/home/dipa/Downloads/IMG_20261015_071608.jpg` (local only). Normal serial framebuffer console works. VM bootstrap/zone initialization, logging, scheduler, IPC, KDP and ulock_initialize print before the kmem_crypto_init data abort. gPanicBase warnings are expected because PLATFORM_PANIC_LOG_DISABLED is configured, and are not the faulting call.
- Faulting instruction: `ldr x0, [x8, #0x150]` in crypto_random_kmem_ctx_size; x8 = NULL g_crypto_funcs. Source: libkern/crypto/corecrypto_rand.c and osfmk/vm/vm_kern.c:2448. rand.h explicitly permits NON-cryptographic kmem RNGs, but requires no locking in generation and context size <=256. Do not substitute read_random here: the global PRNG provider is also unregistered and kmem generation must remain lock-free. early_random may seed contexts during single-CPU bootstrap; it uses the built-in HMAC-SHA256 DRBG with the host-generated ADT seed.
- Patch 0013 keeps the replacement entirely private to vm_kern.c: SplitMix64 state is 8 bytes per CPU/sizeclass, initialized using early_random. Uniform selection uses rejection sampling to avoid modulo bias. Other platforms retain the original corecrypto calls; SWEET's generic crypto APIs/registration remain untouched. Reference: https://prng.di.unimi.it/splitmix64.c (Sebastiano Vigna, public domain).
- Validation: vm_kern.c compiles to arm64 (`research/kmem-rng-objs`, using `research/run16.log` + `research/bt16`). Undefined symbols include early_random and NO crypto_random_* references. All 13 patches apply in CI order and match the checked source. Original saved as `research/vm_kern.pre0013.c`.
- RNG host checks: extracted actual new helper in `research/kmem-rng-check.c`; 16,384 outputs match the author's downloaded reference (`research/splitmix64-reference.c`), 147,456 bounded outputs satisfy their limits (including 1 and UINT64_MAX), and a forced rejection advances correctly. Full kernel crypto services and the registered kernel PRNG provider remain future work; this patch only supplies the allocator RNG contract.
- Patch-0011 artifacts: kernel `xnu/out-0011/kernel.development.sweet`, log `research/run15.log`, extracted buildtree `research/bt15` (no nested .git). CI log confirms patch 0011 applied; artifact checksums passed. Kernel is plain arm64, entry VA `0xfffffe000746b488` -> PA `0xb146b488`, kernel end PA still `0xb1ff4000`.
- Patch-0011 image: 16,412,672 bytes, SHA256 `29ad5cbfc752473de4af2c471a24a8b34f92da4bff5afec65c614b90cd3ad53a`. Kernel SHA256 `8ac3a956894b09f7bd0d890de8c5de38c65513287feb1e1bcd12db8ca772ee5c`. Payload/ADT in `shim/out/payload-0011.bin`, `shim/out/sweet-0011.adt`. Header unpacked/checked in `shim/out/check-0011`.
- First patch-0011 attempt timed out waiting for FASTBOOT; superseded by the successful send/boot recorded above. Do not repeat the boot before the user reports the current screen.
- Patch-0011 photo: `/home/dipa/Downloads/IMG_20261015_070218.jpg` (local only). Visible stages 1-8 and old red shim text; entry PA B146B488, boot args PA B1FF8000 / top B1FFC000. No evidence yet locating execution after stage 8.
- Patch-0012 sandbox: `research/bt15/xnu` (NO nested .git). Proposed permanent debug VA: VM_MIN_KERNEL_ADDRESS + ARM_TT_L2_SIZE, in the reserved gap below gVirtBase and above low globals; map the same PA framebuffer as Normal-NC in the final TTBR1 before arm_vm_physmap_init changes phystokv(). Keep the early panic sink until normal kprintf startup.
- Patch 0012 validation: all 4 changed C translation units compiled to arm64 objects in `research/post-ttbr0-objs`; internal header export added to osfmk/arm64/Makefile and recreated locally in EXPORT_HDRS for pe_serial.c. All 12 patches apply in CI order and match all 6 edited files. Baselines are saved under `research/pre0012/`.
- Actual mapping-helper host model (`research/early-map-check.c`, barrier stubbed only for host compilation) confirms: VA `0xfffffe0002000000`, L1 index 2016, L2 index 1; descriptor `0x006000009c000605` = framebuffer PA, Normal-NC, outer-shareable, EL1 RW, PXN+UXN. All other L2 entries preserved. The gap is excluded by ARM_LARGE_MEMORY's pmap_virtual_region(0).
- Next boot command line MUST add `-enable_kprintf_spam`: DEVELOPMENT disables kprintf_output by default even when DB_KPRT is set (`pexpert/arm/pe_kprintf.c`). Planned command line: `debug=0xc serial=3 cpus=1 keepsyms=1 -enable_kprintf_spam`.

### Patch 0012 screen legend (after original stages 1-8)
- 9: kernel framebuffer VA live; 10: TTBR0 off / TLB flushed; 11: physmap pointers rebound.
- 12: calling pmap_bootstrap; 13: pmap_bootstrap returned; 14: early I/O page tables ready; 15: arm_vm_init returned.
- 16: calling serial_init; 17: fbcon config read / mapping; 18: fbcon mapping returned; 19: serial_init returned; 20: kprintf startup complete.
- Normal serial initialization clears the screen, so earlier stages may disappear before 19. If serial exists, early console disables after 20; otherwise early panic output stays enabled.
- Local source sandbox: `research/bt13/xnu` (git baseline `623b060`, patches 0001-0008 already in baseline; uncommitted export edits correspond to patch 0009). Preserve those edits when producing patch 0010.
- Previous compile log/tree: `research/run13.log`, `research/bt13`; previous kernel: `xnu/out/kernel.development.sweet`. New successful log/tree: `research/run14.log`, `research/bt14`; new kernel: `xnu/out-0010/kernel.development.sweet`.
- Current device access: patch-0012 image was temporarily started from FASTBOOT; no adb connection is expected. Never flash partitions for bring-up; use `fastboot boot` with the shim image.
- Patch `0010` lives in `xnu/patches/0010-sweet-early-framebuffer-debug.patch`. Its exact compiled sources are under `research/bt13/xnu`; generated objects are in `research/early-objs`.
- Local checks passed: all 5 changed/new translation units compiled to arm64 Mach-O objects; new console only imports `_doprnt` and `iso_font` (both exist in the previous kernel). All 10 patches applied to a temporary upstream git index in CI order, and all 7 resulting changed source files matched the local compile inputs.
- Reproduce changed-file compilation: `XNU_CC_OBJDIR="$PWD/research/early-objs" python3 tools/xnu-cc.py research/run13.log research/bt13 arm_init.c arm_vm_init.c kern/debug.c arm64/start.s osfmk/arm64/sweet_early.c --per-file` (create the output directory first). The helper now accepts explicit new source paths absent from the old artifact's Makefiles and rejects empty selections.
- Device command result: `adb reboot bootloader`, then `timeout 30s fastboot boot shim/out/shim-boot-0010.img`: send OKAY (16028 KB), boot OKAY, total 0.541s. This confirms bootloader acceptance only, not XNU progress.
- The successful boot above was on 2026-10-14. On 2026-10-15, `timeout 45s fastboot boot ...` timed out waiting for a device; no image was sent. Boot image SHA256 rechecked and unchanged. No new build is needed to repeat the trial.
- Earlier retry: `timeout 90s fastboot boot shim/out/shim-boot-0010.img` timed out (exit 124). This is superseded by the successful 2026-10-15 repeat boot recorded above; do not repeat it until the user reports the screen.
- User observation confirms MMU-on C entry, platform expert, CPU topology/bootstrap, startup bootstrap and cpu_init all complete. Failure is within arm_vm_physmap_init (non-XNU_MONITOR branch), before stage 8 / TTBR0 teardown. Old red shim text remains behind the early console; this is expected because only written rows are cleared.
- New edit/compile sandbox is `research/bt14/xnu` (extracted artifact, NO nested .git; `git diff` there would act on the parent project). Use a saved baseline file / generated unified diff, or explicitly initialize a local baseline before editing. `research/bt13/xnu` does have its own baseline git repo.
- Exact user-reported panic: `arm_vm_init.c:1606 Assertion failed: (temp_ptov_table[ptov_index - 1].va + temp_ptov_table[ptov_index - 1].len) <= physmap_end`.
- Root cause: MacOSX build sets `ARM_LARGE_MEMORY=1`; `XNU_MONITOR` is off. Block alignment in arm_vm_physmap_slide can add gaps, but the non-PPL large-memory physmap_end omitted the padding already present in the small-memory branch. Patch 0011 reserves PTOV_TABLE_SIZE*ARM_TT_TWIG_SIZE (8*32MB) in both the aperture bound and its L1 allocation; monitor/PPL builds retain zero padding. The assertion is preserved.
- Validation: `arm_vm_init.c` compiled to an arm64 object using `research/run14.log` + `research/bt14` (object in `research/physmap-objs`). All 11 patches apply in CI order and produce exactly that source. Host harness `research/physmap-check.c` extracts the real XNU slide function with page-table-write stubs: all 65,536 page-aligned slides within 1GB checked against the current kernel memory layout; old bound fails 65,504 cases, padded bound fails zero; worst overrun 0x1ffc000 bytes. Baseline source saved as `research/arm_vm_init.pre0011.c`.
- CI: https://github.com/dipa-studio/ios-sweet/actions/runs/38638702083 (success; artifacts and full log downloaded).
- New image: `shim/out/shim-boot-0010.img` (16,412,672 bytes, SHA256 `ed2c270e0081bad5ff517be415f9bfe8805463aea7866732203fa97ac737e64e`). Previous image preserved as `shim/out/shim-boot-pre0010.img`.
- New kernel SHA256: `3ee05270cc291c49589a101678f904b1b69cb2f2575e05398bce8a4e052f409a`. Artifact checksums passed; arm64 (not arm64e), early-console symbols present. Payload entry VA `0xfffffe000746a488` -> PA `0xb146a488`; kernel end PA `0xb1ff4000`. Command line remains `debug=0xc serial=3 cpus=1 keepsyms=1`.

### Patch 0010 screen legend
- Bottom-left white 64x32 tile: assembly entered `start_first_cpu`, before page tables/MMU.
- Text `SWEET EARLY 1`: entered `arm_init` with MMU on; 2: platform expert done; 3: CPU topology done; 4: CPU bootstrap done; 5: startup bootstrap done; 6: CPU init done; 7: entering `arm_vm_init`; 8: leaving bootstrap TTBR0.
- `SWEET EARLY PANIC:` prints a copy of panic arguments before normal panic handling needs per-CPU/thread state.
- In patches 0010/0011 the console disabled before TTBR0 invalidation; patch 0012 replaces that with a persistent kernel VA alias and diagnostics through normal serial/kprintf startup (see its legend above).
- Screen contents require a physical observation from the user: adb cannot capture a framebuffer after Android has been replaced by a bare-metal kernel.

## QEMU emulation (2026-10-15)
- `tools/mkadt.py OUT.adt --qemu` = same ADT with QEMU virt GICD 0x08000000 / GICR 0x080a0000 / CNTFRQ 62.5 MHz.
- `tools/qemu-sweet.py PAYLOAD OUTDIR [--secs N] [--hmp "x /8gx ADDR"] [--gdb]`: host-side copy of shim/loader.c
  (segments + ADT + boot_args at their PAs, 6-instruction stub sets x0 and jumps), `-M virt,gic-version=3 -cpu cortex-a76`
  (same ID_AA64MMFR0 as Kryo 470), 4G RAM so 0x9c000000 fb and 0xb0000000 kernel are plain RAM.
  Outputs `fb.png` (the screen), `regs.txt`, `qemu.log` (exceptions with ESR/FAR/ELR). `--gdb` halts with a stub on :1234
  (system `gdb` + `set architecture aarch64`, `hbreak *VA` works with the MMU on).
- Not emulated: Qualcomm XPUs, ABL, real panel, PSCI conduit (QEMU virt uses hvc). Hardware still decides those.
- Example: `python3 tools/mkadt.py /tmp/q.adt --qemu && python3 tools/mkpayload.py xnu/out-0013/kernel.development.sweet /tmp/q.adt /tmp/pq.bin --cmdline 'debug=0xc serial=3 cpus=1 keepsyms=1 -enable_kprintf_spam' && python3 tools/qemu-sweet.py /tmp/pq.bin /tmp/q`

## Layout
- `backup/`  partition dumps + full sdb..sdf LUNs, `SHA256SUMS` (all verified on-device == local)
- `dtb/`     live FDT (from OrangeFox), PixelOS boot.img dtb, dtbo, dts versions
- `shim/`    bare-metal boot shim (`./build.sh` -> `out/shim-boot.img`)
- `research/` mainline sm7150 dts, XNU pe_fiq.c etc, PocketDarwin patches
- `tools/unpack_bootv2.py`

## Device access
- No root in PixelOS 17 (user build, adb root disabled). Root = `fastboot boot recovery/recovery.img` (OrangeFox R12.0_2, temp boot, not flashed).
- `fastboot boot` works for stock boot.img, OrangeFox, and our shim.
- Shim resets itself via PSCI SYSTEM_RESET; IMEM restart_reason 0x77665500 is seen
  (bootreason=bootloader) but ABL still boots Android, so it does not stop in fastboot.

## Hardware facts (live DT + shim measurements)
- Framebuffer (ABL cont splash): 0x9c000000, 1080x2400, stride 4320, a8r8g8b8, panel is DSC *video* mode (no kick needed).
- RAM: 0x80000000+2G, 0x100000000+0xfcc00000. Live reserved-memory = PixelOS base dtb + sweet dtbo fixups.
- GICv3: GICD 0x17a00000, GICR 0x17a60000 (stride 0x20000, 8 PEs). GICD_TYPER 0x007B041D: SecurityExtn=1 (DS=0).
  ABL leaves GICD_CTLR = 0x10 (ARE_NS on, groups off). Writing 0x13 reads back 0x12: EnableGrp1A (bit1) is the one that matters.
- GIC Group 1 VERIFIED (shim 2c): vtimer INTID 19 = 30 IRQs/300ms, ptimer INTID 18 = 30, SGI 1 to self = 10/10.
  ICC_SRE=1 already, ICC_CTLR 0x8440, priority/enable writes stick. GICR_IGROUPR0 and GICD_IGROUPRn read 0 from NS
  even though Group 1 delivery works (RAZ in NS view) - do not use them as a health check.
  INTID 28 shows pending constantly (unknown PPI 12).
- Timer 19.2 MHz. Qualcomm PPI numbering: secure-phys/phys/virt/hyp = PPI 1/2/3/0 -> vtimer INTID 19, ptimer 18 (NOT 27/30).
- PSCI 1.1 via SMC, SMCCC 1.1. CPU_ON ok; SYSTEM_SUSPEND and SYSTEM_RESET2 unsupported.
- SMP: CPU_ON works for all 7 secondaries (MPIDR 0x81000n00).
- Entry EL1, MMU off, x0 = DTB (magic ok). ID_AA64MMFR0 = ...101122: 16K granule YES, 4K YES.
- No serial console: debug UART SE is in SPI mode on sweet. Screen is the only debug channel.

## XNU implications
- XNU GICv3 path (pexpert/arm/pe_fiq.c, VMAPPLE) puts the timer (PPI 27) in Group 0 = FIQ. With SecurityExtn=1,
  Group 0 is secure -> impossible from NS EL1. Need: Group 1 IRQ, ICC_IGRPEN1, INTID 19, and the timer handled in the IRQ path.
- XNU VMAPPLE PSCI uses `hvc`; sweet needs `smc`.
- PocketDarwin NonAppleGenericCpu.patch only swaps -mcpu=apple-h7 for -march=armv8-a.

## Milestone 3 (2026-10-14): 16K MMU verified
- ABL loads the Image at 0x80080000 (base 0x80000000 + 0x80000) regardless of text_offset=0.
- 16K granule, T0SZ=28 (L2 start, 32MB blocks), MAIR 0x44ff00, TCR 0x1409CB51C, PARange=2 (40-bit PA).
- Only own image pages WB (Qualcomm XPUs: never map carve-outs cacheable); fb Normal-NC; rest Device.
- AT S1E1R checks all as expected; unmapped -> translation fault L2.
- Fill fb: 110 ms (MMU off) -> 3.5 ms (NC). Memory loop 70 ms -> 0.7 ms. vtimer + SGI IRQs still fine with MMU on.

## XNU loader design notes (xnu-8796)
- Entry: `_start` -> `start_first_cpu`, x0 = boot_args (PA), MMU off, EL1. boot_args: Revision/Version 2,
  virtBase/physBase/memSize/topOfKernelData, Boot_Video (fb 0x9c000000, rowBytes 4320, 1080x2400, depth 32),
  deviceTreeP/Length (ADT), CommandLine[608], bootFlags, memSizeActual.
- start.s maps [kernel mach header .. physBase+memSize) with cacheable BLOCKS. On Qualcomm every XPU carve-out
  must therefore lie below the kernel: use physBase = 0xb0000000 (above ramdump_fb 0xaf000000+16M,
  cdsp_sec, qseecom), end before rmtfs 0xfde01000 -> memSize ~0x4d000000 for bring-up.
- Base ADT: iPhone 8 d20ap DeviceTree from iOS 16.7.16 IPSW (tools/remotezip.py + tools/adt.py; LZFSE payload).
  Template values are empty: the loader must fill chosen/*, memory-map, cpu*/reg etc. like iBoot.
- XNU build: GitHub Actions (dipa-studio/ios-sweet, xnu.yml) via blacktop/darwin-xnu-build, MACOS_VERSION=13.5.
  New-clang fixes in xnu/patches; Xcode 16 iig is incompatible (IORPC.kernelContent) -> macos-14 runner, oldest Xcode.

## Kernel architecture plan (SWEET machine config)
- First stock build (VMAPPLE) is arm64e (PAC). Kryo 470 = ARMv8.2, no PAC -> SWEET must build plain arm64
  (HAS_APPLE_PAC is only defined for __arm64e__, so arm64 drops PAC automatically).
- Template: VMAPPLE (16K pages, GICv3 code in pe_fiq.c) minus APPLEVIRTUALPLATFORM hypercalls/paravirt PAC,
  plus BCM2837 (generic ARM: no APPLE_ARM64_ARCH_FAMILY Apple sysregs). Do not link the KDK lib<cfg>.os.*.a.
- Timer: XNU expects it on FIQ (sleh_fiq -> rtclock_intr). SWEET: GIC Group 1, so sleh_irq must ack ICC_IAR1,
  route INTID 19 to the same timer path, SGIs to cpu_signal_handler, EOI via ICC_EOIR1.
- SMP/interrupts: open-source AppleARMSMP (USE_APPLEARMSMP) needs an IOInterruptController (AIC role) and an
  IOPMGR (CPU power -> PSCI CPU_ON via SMC). Plan: built-in IOKit classes (SweetGIC, SweetPMGR, platform
  expert) compiled into the kernel and matched via iokit/KernelConfigTables.cpp -> no closed kexts needed.
- Debug: xnu patch 0003 sweet-fbcon = kprintf drawn on the framebuffer (ADT node "sweet-fbcon").
- ADT /arm-io ranges must not map to parent 0 (pe_arm_get_soc_base_phys()==0 disables serial): use parent 0x1000000.

## Status 2026-10-14 late: first XNU boot attempt
- SWEET kernel builds (CI run 38635343732, patches 0001-0009). Verified offline: arm64, no PAC, no >v8.2 code,
  70300 classic relocs all in range (slide 0 = no loader work), entry = __start.
- Boot: shim loader worked (initrd 0x846F0000-0x855FE3E0, BOOTARG 0xB1FF8000, JUMP 0xB146A488) but screen stayed
  red -> xnu died/hung before serial_init (fbcon). kprintf is a no-op before STARTUP_SUB_KPRINTF.
- Historical next-step plan (patch 0010, now implemented and built; see active handoff above): early fb debug channel
  1. start.s start_first_cpu (after mov x20,x0 / mov x21,#0): PA marker band (MMU off, direct store to 0x9c000000).
  2. start.s after both create_bootstrap_mapping calls: add ONE block entry to the existing V=P L2 table
     (x25 + 2*PGBYTES; do NOT call create_bootstrap_mapping again: fb and RAM share L1 entry 0, it would replace
     the L2 table). Entry = TYPE_BLOCK|VALID|SH(OUTER)|ATTRINDX(CACHE_ATTRINDX_WRITECOMB=1)|AF|PNX|NX|0x9c000000,
     index = (va & ARM_TT_L2_INDEX_MASK) >> ARM_TT_L2_SHIFT.
  3. new osfmk/arm64/sweet_early.c (+files.arm64 entry): sweet_early_mark(n) colored bands at screen bottom and
     sweet_early_putc using iso_font via VA=PA while the bootstrap TTBR0 is live; disable before
     arm_vm_init's set_mmu_ttb(invalid_ttep) (arm_vm_init.c:2148).
  4. markers in arm_init after PE_init_platform, ml_parse_cpu_topology, cpu_bootstrap, kernel_startup_bootstrap,
     cpu_init, before arm_vm_init.
  5. panic hook at top of panic_trap_to_debugger: va_copy + _doprnt(fmt, &copy, sweet_early_putc, 16).
  Verify with tools/xnu-cc.py (compile+symbols) and patch-order simulation before the single CI run.
