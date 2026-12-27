/*
 * Interface to the PIC32 Starter Kit Debugger (SKDE) built into the
 * Microchip PIC32 Ethernet Starter Kit (DM320004).
 *
 * The on-board PIC32MX440F512H (USB bulk 04d8:00e0) provides both direct
 * EJTAG TAP access and native M4K debug routines over EP2 for reading and
 * programming the target flash.  This adapter uses those routines, so no
 * Programming Executive (PE) download is needed.
 *
 * Protocol details: docs/SKDE_PROTOCOL.md.
 *
 * skde_mdi.h contains M4K instruction words from MPLAB X 5.50's commandsDump
 * (Microchip proprietary data, used here only as protocol constants).
 *
 * Copyright (C) 2026 Jonatan R. Fischer
 *
 * This file is part of PIC32PROG project, distributed under the terms of the
 * GNU General Public License (GPL), version 2 or later.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libusb-1.0/libusb.h>

#include "adapter.h"
#include "skde_mdi.h"

#define SKDE_VID        0x04d8
#define SKDE_PID_APP    0x00e0
#define EP_CMD_OUT      0x01
#define EP_CMD_IN       0x81
#define EP_DATA_OUT     0x02
#define EP_DATA_IN      0x82

#define CMD_FW_VERSION  0x00
#define CMD_IR_SEND     0x28
#define CMD_DR_SEND     0x29
#define CMD_MCLR_ON     0x2c
#define CMD_MCLR_OFF    0x2d
#define CMD_GET_STATE   0x31
#define CMD_BOOT_RESET  0xfe
#define CMD_RESET       0xff

#define MTAP_SEL        0x04
#define MTAP_COMMAND    0x07
#define EJTAG_SEL       0x05
#define EJTAG_ADDRESS   0x08
#define EJTAG_DATA      0x09
#define EJTAG_CONTROL   0x0a
#define EJTAG_BOOT      0x0c

typedef struct {
    adapter_t adapter;
    libusb_context *ctx;
    libusb_device_handle *dev;
    int error;                      /* set on USB or protocol error */
} skde_adapter_t;

extern unsigned boot_used;

static void skde_fail(skde_adapter_t *a, const char *msg)
{
    a->error = 1;
    fprintf(stderr, "skde: %s\n", msg);
}

static void skde_check_error(skde_adapter_t *a, const char *what)
{
    if (a->error) {
        fprintf(stderr, "skde: %s aborted after a USB/protocol error\n", what);
        exit(1);
    }
}

static int skde_cmd(skde_adapter_t *a, const unsigned char *cmd, int len,
                    unsigned char *reply, int reply_len)
{
    unsigned char buf[64] = { 0 };
    int actual = 0, rc;

    if (len > 64) {
        skde_fail(a, "command too long");
        return -1;
    }
    memcpy(buf, cmd, len);
    rc = libusb_bulk_transfer(a->dev, EP_CMD_OUT, buf, 64, &actual, 2000);
    if (rc < 0 || actual != 64) {
        skde_fail(a, "EP1 OUT transfer failed");
        return -1;
    }
    if (reply_len) {
        rc = libusb_bulk_transfer(a->dev, EP_CMD_IN, reply, reply_len, &actual, 5000);
        if (rc < 0 || actual < reply_len) {
            skde_fail(a, "EP1 IN transfer failed");
            return -1;
        }
        if (reply[0] != cmd[0]) {
            fprintf(stderr, "skde: unexpected EP1 reply %02x (expected %02x)\n",
                    reply[0], cmd[0]);
            a->error = 1;
            return -1;
        }
    }
    return 0;
}

static int skde_simple(skde_adapter_t *a, unsigned char op, unsigned char len,
                       unsigned char *reply, int reply_len)
{
    unsigned char cmd[2] = { op, len };
    return skde_cmd(a, cmd, 2, reply, reply_len);
}

static unsigned char skde_ir(skde_adapter_t *a, unsigned char ir)
{
    unsigned char cmd[3] = { CMD_IR_SEND, 5, ir };
    unsigned char reply[3];
    if (skde_cmd(a, cmd, 3, reply, 3) < 0) {
        fprintf(stderr, "skde: IR %02x failed\n", ir);
        return 0;
    }
    return reply[2];
}

static unsigned skde_dr32(skde_adapter_t *a, unsigned value)
{
    unsigned char cmd[6] = {
        CMD_DR_SEND, 32,
        value & 0xff, (value >> 8) & 0xff,
        (value >> 16) & 0xff, (value >> 24) & 0xff,
    };
    unsigned char reply[6];
    if (skde_cmd(a, cmd, 6, reply, 6) < 0) {
        fprintf(stderr, "skde: DR %08x failed\n", value);
        return 0;
    }
    return reply[2] | (reply[3] << 8) | (reply[4] << 16) | (reply[5] << 24);
}

static int skde_state(skde_adapter_t *a)
{
    unsigned char reply[3];
    if (skde_simple(a, CMD_GET_STATE, 0, reply, 3) < 0)
        return -1;
    return reply[2];
}

static void skde_mclr(skde_adapter_t *a, int active)
{
    unsigned char reply[3];
    skde_simple(a, active ? CMD_MCLR_ON : CMD_MCLR_OFF, 2, reply, 3);
}

static int skde_dm_exec(skde_adapter_t *a, const uint32_t *words,
                        unsigned addr, unsigned arg1, int send_len,
                        const unsigned char *send, int bulk_in_len,
                        unsigned char *bulk_in, unsigned char *ret);

static int skde_wait_debug_entry(skde_adapter_t *a, int msec);

static void skde_reset_cpu(skde_adapter_t *a)
{
    skde_mclr(a, 1);
    usleep(100000);
    skde_ir(a, EJTAG_SEL);
    skde_simple(a, CMD_RESET, 0, 0, 0);
    skde_simple(a, CMD_RESET, 0, 0, 0);
    skde_ir(a, EJTAG_BOOT);
    skde_ir(a, EJTAG_CONTROL);
    skde_mclr(a, 0);
    usleep(50000);
    skde_check_error(a, "reset");
    if (! skde_wait_debug_entry(a, 3000)) {
        if (! a->error)
            fprintf(stderr, "skde: timeout waiting for debug entry\n");
        skde_check_error(a, "debug entry");
    }
}

static int skde_wait_debug_entry(skde_adapter_t *a, int msec)
{
    int waited = 0, state;
    unsigned char ret[64];

    for (;;) {
        state = skde_state(a);
        if (state < 0)
            return 0;
        if (state == 3)
            break;
        if (waited >= msec)
            return 0;
        usleep(20000);
        waited += 20;
    }
    /* Download DebugEntry into the target and cache its return block,
       as usbcomm.cpp::wait_for_debug_entry() does. The firmware needs a
       short delay before the next EP2 transfer. */
    if (skde_dm_exec(a, DebugEntry, 0, 0, 0, 0, 0, 0, ret) < 0)
        return 0;
    usleep(10000);
    return 1;
}

static void skde_use_4wire(skde_adapter_t *a)
{
    skde_simple(a, 0x20, 1, 0, 0);         /* mode_select(1) */
    skde_mclr(a, 1);
    skde_simple(a, 0x2b, 0, 0, 0);         /* mclr_drive */
    skde_simple(a, 0x25, 0, 0, 0);         /* jtag_drive */
    skde_simple(a, 0x21, 0, 0, 0);         /* twowire_float */
}

/*
 * Execute a 64-word M4K routine via dmcode_download (0x10) + EP2.
 * `send` (if non-null) is written after the routine, and `ret` (if non-null)
 * receives the 64-byte return block, followed by the optional `bulk_in` data.
 */
static int skde_dm_exec(skde_adapter_t *a, const uint32_t *words,
                        unsigned addr, unsigned arg1, int send_len,
                        const unsigned char *send, int bulk_in_len,
                        unsigned char *bulk_in, unsigned char *ret)
{
    unsigned char cmd[12] = { 0x10, 0, 0, 0 };
    unsigned char code[256];
    int actual, rc;

    memcpy(cmd + 4, &addr, 4);
    memcpy(cmd + 8, &arg1, 4);
    if (debug_level > 0)
        fprintf(stderr, "skde: dm exec addr=%08x arg=%u send=%d bulk_in=%d\n",
                addr, arg1, send_len, bulk_in_len);
    if (skde_cmd(a, cmd, 12, 0, 0) < 0)
        return -1;
    memcpy(code, words, sizeof(code));
    rc = libusb_bulk_transfer(a->dev, EP_DATA_OUT, code, sizeof(code), &actual, 10000);
    if (rc < 0 || actual != sizeof(code)) {
        if (debug_level > 0) fprintf(stderr, "skde: dm code write: %s\n", libusb_error_name(rc));
        a->error = 1;
        return -1;
    }
    if (send && send_len) {
        rc = libusb_bulk_transfer(a->dev, EP_DATA_OUT, (unsigned char *) send,
                                  send_len, &actual, 10000);
        if (rc < 0 || actual != send_len) {
            if (debug_level > 0) fprintf(stderr, "skde: dm send: %s\n", libusb_error_name(rc));
            a->error = 1;
            return -1;
        }
    }
    if (bulk_in && bulk_in_len) {
        rc = libusb_bulk_transfer(a->dev, EP_DATA_IN, bulk_in, bulk_in_len, &actual, 10000);
        if (rc < 0 || actual < bulk_in_len) {
            if (debug_level > 0)
                fprintf(stderr, "skde: dm bulk-in %d bytes: %s, actual=%d\n",
                        bulk_in_len, libusb_error_name(rc), actual);
            a->error = 1;
            return -1;
        }
    }
    if (ret) {
        rc = libusb_bulk_transfer(a->dev, EP_DATA_IN, ret, 64, &actual, 10000);
        if (rc < 0 || actual < 64) {
            if (debug_level > 0)
                fprintf(stderr, "skde: dm ret: %s, actual=%d\n",
                        libusb_error_name(rc), actual);
            a->error = 1;
            return -1;
        }
    }
    return 0;
}

static unsigned skde_get_idcode(adapter_t *adapter)
{
    skde_adapter_t *a = (skde_adapter_t *) adapter;
    unsigned idcode;

    skde_use_4wire(a);
    skde_ir(a, EJTAG_SEL);
    skde_simple(a, CMD_RESET, 0, 0, 0);
    skde_simple(a, CMD_RESET, 0, 0, 0);
    skde_ir(a, 32);                        /* ir_check_fpga */
    skde_ir(a, MTAP_SEL);
    skde_ir(a, 1);                         /* MTAP_IDCODE */
    idcode = skde_dr32(a, 0);
    skde_check_error(a, "IDCODE read");
    skde_reset_cpu(a);                    /* pic32_reset + DebugEntry via EP2 */
    return idcode;
}

static unsigned skde_read_word(adapter_t *adapter, unsigned addr)
{
    skde_adapter_t *a = (skde_adapter_t *) adapter;
    unsigned char ret[64];
    unsigned value = 0;

    if (skde_dm_exec(a, ReadWord, addr | 0xa0000000, 0, 0, 0, 0, 0, ret) == 0)
        memcpy(&value, ret + 4, 4);
    skde_check_error(a, "read_word");
    return value;
}

static void skde_read_data(adapter_t *adapter, unsigned addr,
                           unsigned nwords, unsigned *data)
{
    skde_adapter_t *a = (skde_adapter_t *) adapter;
    unsigned char *dst = (unsigned char *) data;
    unsigned bytes = nwords * 4;
    unsigned src = addr | 0xa0000000;
    unsigned char ret[64];

    /* Unaligned leading bytes */
    while (bytes && (src & 3)) {
        if (skde_dm_exec(a, ReadByte, src++, 0, 0, 0, 0, 0, ret) < 0) {
            fprintf(stderr, "skde: read_byte failed\n");
            exit(1);
        }
        *dst++ = ret[4];
        --bytes;
    }
    if (!bytes)
        return;

    unsigned char *buf = malloc(8192 * 4);
    if (!buf) {
        fprintf(stderr, "skde: out of memory\n");
        exit(1);
    }
    while (bytes) {
        unsigned chunk = (bytes + 127) / 128 * 32;
        if (chunk > 8192)
            chunk = 8192;
        int ok = 0;
        for (int attempt = 0; attempt < 3 && !ok; attempt++) {
            a->error = 0;
            ok = skde_dm_exec(a, Copyfromram, src, chunk, 0, 0,
                              chunk * 4, buf, ret) == 0;
            if (!ok) {
                /* Re-enter debug entry (clears any pending target interrupt)
                   before retrying the copy. */
                usleep(20000);
                skde_get_idcode(&a->adapter);
            }
        }
        if (!ok) {
            fprintf(stderr, "skde: copyfromram failed at %08x\n", src);
            exit(1);
        }
        unsigned take = bytes < chunk * 4 ? bytes : chunk * 4;
        memcpy(dst, buf, take);
        dst += take;
        bytes -= take;
        src += chunk * 4;
    }
    free(buf);
}

static unsigned skde_phys_addr(unsigned addr)
{
    if (addr >= 0xA0000000 && addr < 0xC0000000)
        return addr - 0xA0000000;
    if (addr >= 0x80000000 && addr < 0xA0000000)
        return addr - 0x80000000;
    return addr;
}

static void skde_program_word(adapter_t *adapter, unsigned addr, unsigned word)
{
    skde_adapter_t *a = (skde_adapter_t *) adapter;
    unsigned char ret[64];
    int waited = 0;

    addr = skde_phys_addr(addr);
    if (skde_dm_exec(a, Pgmword, addr, word, 0, 0, 0, 0, ret) < 0) {
        fprintf(stderr, "skde: program_word at %08x failed\n", addr);
        exit(1);
    }
    for (;;) {
        int state = skde_state(a);
        if (state == 4)
            break;
        if (state < 0) {
            fprintf(stderr, "skde: program_word at %08x lost USB connection\n", addr);
            exit(1);
        }
        if (waited++ > 500) {
            fprintf(stderr, "skde: timeout after program_word at %08x\n", addr);
            exit(1);
        }
        usleep(1000);
    }
}

static void skde_program_double_word(adapter_t *adapter, unsigned addr,
                                     unsigned word0, unsigned word1)
{
    skde_program_word(adapter, addr, word0);
    skde_program_word(adapter, addr + 4, word1);
}

static void skde_program_quad_word(adapter_t *adapter, unsigned addr,
                                   unsigned word0, unsigned word1,
                                   unsigned word2, unsigned word3)
{
    skde_program_word(adapter, addr, word0);
    skde_program_word(adapter, addr + 4, word1);
    skde_program_word(adapter, addr + 8, word2);
    skde_program_word(adapter, addr + 12, word3);
}

static void skde_program_block(adapter_t *adapter, unsigned addr, unsigned *data)
{
    skde_adapter_t *a = (skde_adapter_t *) adapter;
    unsigned char ret[64];
    /* pic32prog calls program_block with up to 256 words (target_program_block).
       Replicate usbcomm.cpp::write_pmem_raw() for the flash ranges. */
    unsigned nwords = 256;
    unsigned aligned = (nwords * 4 + 127) / 128 * 32;   /* words */
    unsigned char pgmloop[128];
    unsigned char buf[aligned * 4];

    memcpy(pgmloop, PgmLoop, sizeof(pgmloop));
    memset(buf, 0xff, sizeof(buf));
    memcpy(buf, data, nwords * 4);

    /* NVMADDR expects a physical address (0x1d...... / 0x1fc......),
       while pic32prog passes KSEG0/KSEG1 virtual addresses. */
    addr = skde_phys_addr(addr);

    /* Boot flash cannot be programmed by the PFM row prologue (FlashProlog);
       use Pgmword (NVMCON=0x4001) word programming instead. */
    if (addr >= 0x1FC00000 && addr < 0x1FC03000) {
        for (unsigned i = 0; i < nwords; i++) {
            unsigned word = data[i];
            if (word != 0xFFFFFFFF)
                skde_program_word(adapter, addr + i * 4, word);
        }
        return;
    }

    /* Load pgmLoop into target RAM at 0xa0000820. */
    if (skde_dm_exec(a, Copytoram, 0xa0000820, 32,
                     sizeof(pgmloop), pgmloop, 0, 0, ret) < 0) {
        fprintf(stderr, "skde: copytoram pgmLoop failed\n");
        exit(1);
    }

    /* flashProlog + data: the firmware does not send a 64-byte return block
       for this routine; allow the row programming to finish. */
    if (skde_dm_exec(a, FlashProlog, addr, aligned,
                     sizeof(buf), buf, 0, 0, 0) < 0) {
        fprintf(stderr, "skde: flashProlog at %08x failed\n", addr);
        exit(1);
    }
    usleep(50000);
}

static void skde_erase_chip(adapter_t *adapter)
{
    skde_adapter_t *a = (skde_adapter_t *) adapter;
    unsigned char ret[64];
    const char *erase_bfm = getenv("PIC32PROG_ERASE_BFM");

    /* Guard against erasing the boot flash without a replacement image:
       erasing BFM and DEVCFG disables the on-board debugger. */
    if (erase_bfm != NULL && strcmp(erase_bfm, "1") == 0 && ! boot_used) {
        fprintf(stderr, "skde: PIC32PROG_ERASE_BFM=1 requires an input file "
                "containing boot flash/DEVCFG data; aborting before erase\n");
        exit(1);
    }

    /* Erase program flash only (ErasePFM), preserving the boot flash
       and DEVCFG configuration words. */
    if (skde_dm_exec(a, ErasePFM, 0, 0, 0, 0, 0, 0, ret) < 0) {
        fprintf(stderr, "skde: erase_pfm failed\n");
        exit(1);
    }
    usleep(50000);

    /* Erase boot flash too only when explicitly requested as "1" (recovery /
     * bootloader update). ErasePFM (NVMCON=0x4005) does not touch BFM. */
    if (erase_bfm != NULL && strcmp(erase_bfm, "1") == 0) {
        fprintf(stderr, "skde: erasing boot flash and DEVCFG as requested\n");
        /* BFM consists of three 4 KB pages (12 KB total on MX795F512L).
         * NVMCON=0x4004 is Page Erase; NVMADDR selects the page. */
        for (unsigned page = 0; page < 3; page++) {
            if (skde_dm_exec(a, EraseBFM, 0x1FC00000 + page * 0x1000,
                             0, 0, 0, 0, 0, ret) < 0) {
                fprintf(stderr, "skde: erase_bfm failed\n");
                exit(1);
            }
            usleep(50000);
        }
    }
    skde_reset_cpu(a);
}

static void skde_close(adapter_t *adapter, int power_on)
{
    skde_adapter_t *a = (skde_adapter_t *) adapter;
    unsigned char ret[64];
    uint32_t entry_exit_store[16], exec_run[64];

    /* Leave EJTAG debug mode with the SKDE Exec_run routine when the target
       is halted in debug entry (state 3), then boot normally. */
    if (skde_state(a) == 3) {
        if (skde_dm_exec(a, DebugEntry, 0, 0, 0, 0, 0, 0, ret) == 0) {
            memcpy(entry_exit_store, ret, 64);
            memcpy(exec_run, Exec_run, sizeof(exec_run));
            memcpy(exec_run + 12, entry_exit_store + 6, 10 * 4);
            skde_dm_exec(a, exec_run, 0, 0, 0, 0, 0, 0, 0);
        }
    }
    skde_mclr(a, 1);
    usleep(20000);
    skde_ir(a, EJTAG_SEL);
    skde_simple(a, CMD_RESET, 0, 0, 0);
    skde_simple(a, CMD_RESET, 0, 0, 0);
    skde_ir(a, 0x0d);                      /* ETAP_NORMALBOOT */
    skde_mclr(a, 0);
    usleep(20000);
    (void) power_on;
    libusb_release_interface(a->dev, 0);
    libusb_close(a->dev);
    libusb_exit(a->ctx);
    free(a);
}

adapter_t *adapter_open_skde(int vid, int pid, const char *serial)
{
    skde_adapter_t *a;
    unsigned char reply[6];

    (void) vid;
    (void) pid;
    (void) serial;

    a = calloc(1, sizeof(*a));
    if (!a)
        return 0;
    if (libusb_init(&a->ctx) < 0) {
        free(a);
        return 0;
    }
    a->dev = libusb_open_device_with_vid_pid(a->ctx, SKDE_VID, SKDE_PID_APP);
    if (!a->dev) {
        libusb_exit(a->ctx);
        free(a);
        return 0;
    }
    if (libusb_claim_interface(a->dev, 0) < 0) {
        libusb_close(a->dev);
        libusb_exit(a->ctx);
        free(a);
        return 0;
    }
    if (skde_simple(a, CMD_FW_VERSION, 2, reply, 6) < 0) {
        libusb_release_interface(a->dev, 0);
        libusb_close(a->dev);
        libusb_exit(a->ctx);
        free(a);
        return 0;
    }
    a->adapter.flags = AD_READ | AD_WRITE | AD_ERASE | AD_PROBE;
    a->adapter.close = skde_close;
    a->adapter.get_idcode = skde_get_idcode;
    a->adapter.read_word = skde_read_word;
    a->adapter.read_data = skde_read_data;
    a->adapter.load_executive = 0;         /* use native SKDE MDI routines */
    a->adapter.verify_data = 0;            /* pic32prog verifies via read_data */
    a->adapter.program_block = skde_program_block;
    a->adapter.program_row = 0;            /* block path used by target.c */
    a->adapter.program_word = skde_program_word;
    a->adapter.program_double_word = skde_program_double_word;
    a->adapter.program_quad_word = skde_program_quad_word;
    a->adapter.erase_chip = skde_erase_chip;
    printf("Adapter: PIC32 Starter Kit (SKDE) Version %u.%u\n", reply[3], reply[2]);
    return &a->adapter;
}
