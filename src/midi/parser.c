/*
 * parser.c - one MIDI input port's byte stream, turned into messages
 * (bm_midi.h).  A state machine with no memory beyond four bytes: whatever
 * arrives, it allocates nothing, cannot get stuck and is back in step at
 * the next status byte.
 */
#include "breadmix/bm_midi.h"

#include <string.h>

void bm_midi_parser_init(bm_midi_parser *p)
{
    memset(p, 0, sizeof *p);
}

/* Data bytes that follow a status byte below 0xF8; -1 = not a message. */
static int data_bytes(uint8_t status)
{
    if (status < 0xF0) return (status & 0xE0) == 0xC0 ? 1 : 2;   /* Cn and Dn have one */
    switch (status) {
    case 0xF1: case 0xF3: return 1;   /* time code quarter frame, song select */
    case 0xF2:            return 2;   /* song position */
    case 0xF6:            return 0;   /* tune request */
    default:              return -1;  /* F0, F7: SysEx; F4, F5: undefined */
    }
}

static bool emit(bm_midi_msg *out, uint8_t status, uint8_t d1, uint8_t d2, uint8_t len)
{
    out->status = status;
    out->data1 = d1;
    out->data2 = d2;
    out->len = len;
    return true;
}

bool bm_midi_parser_feed(bm_midi_parser *p, uint8_t byte, bm_midi_msg *out)
{
    /* Realtime messages may stand anywhere, inside another message and
     * inside System Exclusive, and change nothing about either. */
    if (byte >= 0xF8) {
        if (byte == 0xF9 || byte == 0xFD) return false;   /* undefined */
        return emit(out, byte, 0, 0, 1);
    }

    if (byte & 0x80) {
        /* Any other status byte ends System Exclusive, also without the
         * F7 (the device was unplugged or is broken), and drops a message
         * that was not complete. */
        const int n = data_bytes(byte);
        p->have = 0;
        p->in_sysex = byte == 0xF0;
        p->status = n > 0 ? byte : 0;   /* system messages end running status */
        return n == 0 ? emit(out, byte, 0, 0, 1) : false;
    }

    if (p->in_sysex || p->status == 0) return false;   /* SysEx data, or out of step */
    const uint8_t status = p->status;
    if (data_bytes(status) == 2 && p->have == 0) {
        p->data1 = byte;
        p->have = 1;
        return false;
    }
    if (status >= 0xF0) p->status = 0;   /* only channel messages have running status */
    if (p->have == 0) return emit(out, status, byte, 0, 2);
    p->have = 0;
    return emit(out, status, p->data1, byte, 3);
}
