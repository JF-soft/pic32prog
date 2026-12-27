# Using pic32prog with the PIC32 Ethernet Starter Kit (DM320004)

This fork of [`sergev/pic32prog`](https://github.com/sergev/pic32prog)
adds `adapter-skde.c` for the **SKDE on-board debugger** (PIC32MX440F512H,
USB bulk `04d8:00e0`) of the Microchip **PIC32 Ethernet Starter Kit
(DM320004)**. Upstream `pic32prog` only supports HID adapters and cannot see
this board.

- Fork: `https://github.com/JF-soft/pic32prog` (branch `master`)
- License: GPL-2.0-or-later (same as upstream)
- Wire protocol: [`SKDE_PROTOCOL.md`](SKDE_PROTOCOL.md)
- Arch package: `pic32prog-skde-git` (`~/AUR/pic32prog-skde-git/`),
  `conflicts=('pic32prog' 'pic32prog-debug' 'pic32prog-git' ...)`,
  `provides=('pic32prog')`

## Install (Arch / Omarchy)

```bash
cd ~/AUR/pic32prog-skde-git
makepkg -si
```

Access to `04d8:00e0` (and `04d8:00e1` bootloader) uses the udev rule shipped
in [`udev/71-pic32-starterboard.rules`](../udev/71-pic32-starterboard.rules)
(`MODE="0666"`, no `TAG+="uaccess"`), so no `sudo` is needed. Disable the
MPLAB X `z0*_mchp*.rules` if the device node comes up as `0600` after a power
cycle (see the comments in the rule file).

## Usage

```bash
pic32prog                                   # auto-detect (probe)
pic32prog -D                                # verbose
pic32prog -r backup.bin 0x1d000000 524288   # read 512 KB program flash
pic32prog -r boot.bin 0x1fc00000 12288      # read 12 KB boot flash (DEVCFG)
pic32prog firmware.hex                      # program + verify
pic32prog -v firmware.hex                   # verify only
```

Expected probe output:

```
Adapter: PIC32 Starter Kit (SKDE) Version 2.8
    Processor: MX795F512L (id 04307053)
 Flash memory: 512 kbytes
  Boot memory: 12 kbytes
```

Addresses are **physical**: `0x1d000000` for program flash, `0x1fc00000` for
boot flash. Intel HEX files must include an Extended Linear Address record
(type 04, **big-endian**), e.g. `:020000041D07D6` for `0x1D07xxxx`.

## Implementation notes

- `adapter-skde.c` uses the native M4K routines of the SKDE firmware over EP2
  (`ReadWord`, `Copyfromram`, `Copytoram`, `Pgmword`, `FlashProlog`/`PgmLoop`,
  `ErasePFM`), and the TAP commands `0x28`/`0x29` for IDCODE and control.
- `erase_chip()` uses **`ErasePFM`**, erasing only program flash so boot flash
  and DEVCFG configuration words are never wiped by a regular program
  operation.
- `skde_close()` loads `DebugEntry`, patches `entry_exit_store[6..15]` into
  `Exec_run` (`DERET`) and selects `ETAP_NORMALBOOT` + MCLR pulse, so the
  target application keeps running **without a power cycle** (verified with
  the original blinky firmware).
- `skde_mdi.h` contains 64-word M4K instruction tables from MPLAB X 5.50's
  `commandsDump` (Microchip proprietary data, used only as protocol
  constants).

## Verified results

- Read 524288 bytes of program flash and 12288 bytes of boot flash (~66 KB/s).
- Program + verify a 128-byte test pattern at `0x1d07f000`.
- Full restoration from `bin/orig/` backups byte-for-byte with `cmp`
  (program + boot including DEVCFG `7fffffff ff7feedb fff8ffd9 3fffffff`).

If the debugger is ever forced into `04d8:00e1` bootloader mode, reflash
`P3201SK0208.BIN` from MPLAB X 5.50's `SKDE.jar` as described in
[`SKDE_PROTOCOL.md`](SKDE_PROTOCOL.md).

## Boot flash erase / programming fixes (2.0.267)

- `skde_program_block()` now reads boot flash words with `data[i]` (the
  previous `data + i * 4` on an `unsigned *` advanced 16 bytes per word).
- `ErasePFM` (`NVMCON=0x4005`) erases program flash only. To erase boot flash,
  `skde_erase_chip()` provides `EraseBFM` using Page Erase (`NVMCON=0x4004`)
  over the three 4 KB BFM pages, enabled **only** when
  `PIC32PROG_ERASE_BFM=1` is set exactly to `1` (so normal `west flash` never
  touches the bootloader or DEVCFG). Erasing BFM requires an input file that
  contains boot flash/DEVCFG data; otherwise the operation aborts before any
  erase.
- Verified on DM320004: BFM readback SHA256 matches the original backup
  byte-for-byte, three consecutive program+verify cycles pass, and
  `ejtag_state` stays 2 (run).
