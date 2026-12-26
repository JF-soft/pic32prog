# SKDE USB Protocol (`04d8:00e0` / `04d8:00e1`)

Engineering documentation of the **SKDE (Starter Kit Debugger / Executive)**
USB protocol used by the on-board debugger of the **Microchip PIC32 Ethernet
Starter Kit (DM320004, 2010)** and the **PIC32 Starter Kit (DM320001)**.

> **Status:** derived from the C sources that Microchip bundles inside
> `SKDE.jar` (MPLAB X IDE v5.50) and **verified on real hardware** with a
> PIC32MX795F512L (IDCODE `0x04307053`). No public specification of this
> protocol exists outside those sources.

## 0. License and scope

- The Microchip sources (`usbcomm.cpp`, `bootloader.h`, `starterkitshell.cpp`,
  `skde.skde`, `mpusbapi.h`) are **proprietary** (see `mpusbapi.h`: supplied
  solely for use with Microchip PICmicro products, all rights reserved). They
  are kept as **local research references only**; no Microchip source code is
  copied into this project or redistributed.
- This document describes **wire-level facts** (opcodes, packet layouts,
  sequences, observed states). `adapter-skde.c` is an independent
  implementation on top of libusb-1.0. `skde_mdi.h` contains 64-word M4K
  instruction tables from `commandsDump` used strictly as protocol constants
  to interoperate with the debugger firmware.

## 1. USB enumeration and permissions

| Mode | VID:PID | Name | Interface | Endpoints |
|---|---|---|---|---|
| Application | `04d8:00e0` | «PIC32 Starter Board» / «Microchip Custom USB Device» | vendor bulk, class 0, `iSerial` = board serial (e.g. `BUR101837114`) | EP1 OUT `0x01`, EP1 IN `0x81` (commands); EP2 OUT `0x02`, EP2 IN `0x82` (data) |
| Bootloader | `04d8:00e1` | «Microchip Custom USB Device» | vendor bulk, class 0, `iSerial` = `000000000000` | EP1 OUT `0x01`, EP1 IN `0x81` only |

Both are USB Full Speed (12 Mbps), `bMaxPacketSize0 = 8`, 64-byte bulk packets,
bus-powered (500 mA). They are **not HID**, so `pic32prog` upstream (which only
opens HID `0033`/`900a`/`8107`/`8108`) cannot see them.

On Arch Linux, a `uaccess` udev rule grants access without `sudo`:

```
SUBSYSTEM=="usb", ATTRS{idVendor}=="04d8", ATTRS{idProduct}=="00e0|00e1|8107", MODE="0660", TAG+="uaccess"
```

### Hardware (DS61166A, Fig. A-7)

- U1 = **PIC32MX440F512H** (QFN-64), 8 MHz crystal Y1, USB D+/D- wired
  directly to J1 (mini-B, «Debug USB»). Same MCU as the PICkit3, but running
  Microchip's SKDE firmware, **not** *PICkit3 scripting*.
- Target PIC32MX795F512L connections:
  - **4-wire JTAG**: `TDI/RA4` → U1 pin 50, `TMS/RA0` → 49, `TCK/RA1` → 48,
    `TDO/RA5` → 46 (J2 also exposes TCK/TMS/TDO/TDI).
  - **2-wire ICSP** (`PGC2/RB6`, `PGD2/RB7`, `MCLR`) → U1 pins 4/6/8 and J2
    pins 128/130/132 (the SKDE firmware uses the 4-wire JTAG path).
  - `DBG_MCLR`, `CPU_ON`, `DBG_SMSCL/SDA`, `VDD_SENSE`, `VPP_SENSE`.
- **J3 (`DBG_ICSP`)** is the ICSP header of U1 (the debugger itself), **not**
  the target.

## 2. General command format

Commands are written to **EP1 OUT**, padded to **64 bytes**, as:

```
[opcode] [len] [payload...]
```

`len` specifies the expected response/data length; the firmware consumes only
the bytes it needs. Responses arrive on **EP1 IN** and usually echo the opcode
in byte 0:

```
[opcode] [status/len] [data...]
```

**EP2 OUT/IN** is used for downloading 64-word M4K debug routines
(`dmcode_download`, 256 bytes) and reading back their 64-byte result block.

### Firmware version (both modes)

- Request: `00 02` (padded to 64 bytes).
- Response (6 bytes): `00 02 <minor> <major> '1' '0'`.
- Verified on the board: `00 02 08 02 31 30` → **version 2.8**
  (`result[2] = 0x08` in application mode, `0x00` in bootloader;
  `result[4..5] = '1','0'` → `0x3031`, the «PIC32» type identifier).
- `starterkitshell.cpp` documents the first 4 bytes as
  `<READ_VERSION><0x02><MINOR_VER><MAJOR_VER>`.
- Matching application image: `P3201SK0208.BIN` (64 KiB, `SKDE_32_01` in
  `tex.jar`), loaded at `0x9d020200`.

## 3. Bootloader commands (`04d8:00e1`)

Commands with addresses use a 6-byte header:
`[cmd, len, addrL, addrH, addrU, addrM]` (little-endian, KSEG0 `0x9d......`).

| Opcode | Name | Request | Response | Effect |
|---|---|---|---|---|
| `0x00` | `fw_version` | `00 02` | 6 bytes `00 02 00 02 31 30` | version/mode (`mode = 0x00`) |
| `0x01` | `boot_read_flash` | `01 00 <addr4>` | 7 bytes (last = data) | no response observed on this board |
| `0x02` | `boot_write_flash` | `02 10 <addr4> <16 bytes>` | 1 byte `02` | write a 16-byte block |
| `0x03` | `boot_erase_flash` | `03 01 <addr4>` | 1 byte `03` | erase one 0x1000-byte page |
| `0x09` | `boot_write_checksum` | `09 00` | 1 byte `09` | mark application valid for boot |
| `0x0a` | `checksum_invalidate` | `0a 00` | 1 byte `0a` | invalidate checksum → force bootloader on next reset |
| `0xfe` | `boot_reset_cmd` | `fe 00` | **none** (USB disconnects) | reset U1; enters `00e0` if checksum valid, else `00e1` |
| `0xff` | `reset_cmd` | `ff 00` | — | firmware reset |

### Firmware update / recovery sequence (verified)

Mirrors `MCHPBootloaderWriteImage()` and `signal_boot_normal()`:

1. Open `04d8:00e1`, check `fw_version()` (`mode == 0`).
2. Erase `0x9d020000 .. 0x9d078000` in `0x1000` steps with
   `0x03 01 <addr4>` (each returns `03`).
3. Write the image (`P3201SK0208.BIN`) starting at **`0x9d020200`** in
   16-byte blocks with `0x02 10 <addr4> <16 bytes>` (each returns `02`);
   all-`0xff` blocks may be skipped.
4. Send `09 00` → returns `09`.
5. Send `fe 00` → USB disconnect and re-enumeration as **`04d8:00e0`** with
   version `00 02 08 02 31 30`.

> **Caution:** sending `0x0a` (`checksum_invalidate`) followed by `0xfe`
> (`boot_reset_cmd`) in application mode leaves the debugger stuck in `00e1`
> even across power cycles. `09 00` + reset alone was not enough in our case,
> but a full image reflash restored application mode.

## 4. Application commands (`04d8:00e0`)

| Opcode | Name | Request | Observed / documented response |
|---|---|---|---|
| `0x00` | `fw_version` | `00 02` | 6 bytes `00 02 08 02 31 30` (`mode = 0x08`) |
| `0x0a` | `checksum_invalidate` | `0a 00` | 1 byte `0a` — **invalidates app; use only to enter bootloader** |
| `0x10` | `dmcode_download` | `10 00 00 00 <addr4> <arg1_4> <arg2_4>` (12 bytes) | no reply; followed by 256 bytes on EP2 OUT and 64 bytes on EP2 IN |
| `0x20` | `mode_select` | `20 <mode>` | no reply (`setMode(1)` = 4-wire) |
| `0x21` / `0x22` | `twowire_float` / `twowire_drive` | `21 00` / `22 00` | no reply |
| `0x23` | `twowire_scan` | `23 04 4d 43 48 50` («MCHP») | 6 bytes |
| `0x24` / `0x25` | `jtag_float` / `jtag_drive` | `24 00` / `25 00` | no reply |
| `0x28` | `ir_send` | `28 05 <ir>` (5-bit IR) | 3 bytes `[28, 0, <ir_readback>]` |
| `0x29` | `dr_send` | `29 20 <dr32 LE>` | 6 bytes `[29, .., <dr32 LE>]` |
| `0x2a` / `0x2b` | `mclr_float` / `mclr_drive` | `2a 00` / `2b 00` | no reply |
| `0x2c` | `mclr_on` | `2c 02` | 3 bytes `2c 02 01` (MCLR asserted) |
| `0x2d` | `mclr_off` | `2d 02` | 3 bytes `2d 02 01` (MCLR released) |
| `0x30` | `blast_test` | `30 00` | — |
| `0x31` | `get_ejtag_state` | `31 00` | 3 bytes `[31, 00, <state>]`: `2` = run, `3` = debug entry, `4` = idle |
| `0x32` | `exec_stop` | `32 00` | no reply |
| `0xfe` | `boot_reset_cmd` | `fe 00` | **none**: resets into bootloader `00e1` |
| `0xff` | `reset_cmd` | `ff 00` | used twice by `jtag_reset()`; does **not** reset the debugger |

EJTAG IR constants (`usbcomm.cpp` / `ejtag.h`): `MTAP_SEL=0x4`,
`EJTAG_SEL=0x5`, `MCHP_CMD=0x7`, `EJTAG_ADDRESS=0x8`, `EJTAG_DATA=0x9`,
`EJTAG_CONTROL=0xa`, `EJTAG_BOOT=0xc`, `EJTAG_NORMALBOOT=0x0d`,
`EJTAG_FASTDATA=0xe`.

### Verified TAP / EJTAG PrAcc access

`0x28` (IR) and `0x29` (DR32) give direct TAP control without EP2:

```
ir(0x05)                     -> ETAP (TAP_SW_ETAP)
ir(0x0a) ; dr32(value)       -> EJTAG_CONTROL  (returns current control)
ir(0x08) ; dr32(0)           -> EJTAG_ADDRESS  (pending access address)
ir(0x09) ; dr32(value)       -> EJTAG_DATA     (instruction / data)
ir(0x04) ; ir(0x01) ; dr32(0) -> MTAP IDCODE (0x04307053)
```

- After `jtag_idcode()` + `pic32_reset()` (100 ms after `mclr_on`, 50 ms after
  `mclr_off`), `get_ejtag_state()` reaches **3** (*debug entry*) briefly and
  the M4K starts fetching instructions via PrAcc at **`0xFF200400`**
  (`PROBTRAP=1`; `ejtagproxy` uses `0xFF200200` for `PROBTRAP=0`).
- Control register readback: `0x4004c008` (`CONTROL_PRACC=1<<18`,
  `CONTROL_PROBTRAP=1<<14`, `CONTROL_DM=1<<3`).
- Debug memory map (as in `ejtagproxy/ejtag.h`): `PRACC_PARAM_IN=0xFF201000`,
  `PRACC_PARAM_OUT=0xFF202000`, `PRACC_STACK=0xFF204000`.
- To feed an instruction: `dr32(word)` on `EJTAG_DATA`, then
  `dr32(CTRL_BASE)` on `EJTAG_CONTROL` (clear `CONTROL_PRACC`) to let the CPU
  execute one step. To accept a CPU store: `dr32(0)` on `EJTAG_DATA`, then the
  same ack.

### Native M4K debug routines over EP2

`dmcode_download` (`0x10`) plus a 256-byte EP2 OUT write of 64 instruction
words executes M4K code on the target and returns a 64-byte block on EP2 IN.
Verified routines from `commandsDump`: `DebugEntry`, `ReadWord`, `ReadByte`,
`Copyfromram`, `Copytoram`, `Pgmword`, `ErasePFM`, `FlashProlog`, `PgmLoop`,
`Exec_run`. `dmcode_download` layout: `[0x10, 0, 0, 0, <addr4>, <arg1_4>,
<arg2_4>]`; `addr` goes to `dmcode_download[1]` (bytes 4..7), `arg1` to
`[2]` (bytes 8..11).

### Leaving EJTAG debug mode without a power cycle

1. Reach state 3 (*debug entry*) and run `DebugEntry` → capture 16 words of
   `entry_exit_store` from the 64-byte return block.
2. Patch `entry_exit_store[6..15]` (10 words) into `Exec_run[12..21]` and run
   `dm_exec(Exec_run)` **without** reading a return block: the routine restores
   registers and executes `DERET`.
3. `ir(0x05)` + two `0xff` pulses + `ir(0x0d)` (`ETAP_NORMALBOOT`) +
   `mclr_on` (20 ms) + `mclr_off`.

Result: `get_ejtag_state() == 2` (*run*) and the application keeps running.

> **Timing note:** polling `get_ejtag_state()` in a loop makes the brief
> state-3 window disappear and can desynchronize the EP1 reply queue (states
> 7/9/254). After `mclr_off`, wait ~50 ms and issue `DebugEntry` immediately.

### Verified readings

| Address | Value | Meaning |
|---|---|---|
| `0xBFC00000` | `0x3c1a9fc0` | `lui $26,0x9fc0` (boot flash reset stub) |
| `0x9D001000` | `0x03e00008` | `jr $ra` (program flash) |
| `0x80000000` | `0x00000000` | RAM |
| `0xBF80F220` | `0x04307053` | DEVID (PIC32MX795F512L) |
