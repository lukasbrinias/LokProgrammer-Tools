/* Copyright (c) 2026 Lukas Brinias
 * SPDX-License-Identifier: MIT
 *
 * lok-check: reads or writes a CV, or sends a DCC packet. Every command powers the track.
 *
 *     lok-check PORT read CV
 *     lok-check PORT write CV VALUE
 *     lok-check PORT drive BYTE...     (hex, the checksum included)
 *
 * PORT is COM7 or /dev/ttyUSB0, say. Any failure, and Ctrl+C, switch the track off. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lokprogrammer.h"
#include "port.h"

#define MAIN_MA 500

static lok_session session;     /* all zeros: idle */

typedef enum { NONE, READ, WRITE, DRIVE } action;

/* lokprogrammer.h's loop; false on an error, a failed port or Ctrl+C. */
static bool run(port *p) {
    static const char *const errors[] = {
        [LOK_ERROR_TIMEOUT] = "no answer",
        [LOK_ERROR_REPLY] = "unexpected reply",
        [LOK_ERROR_REFUSED] = "refused",
        [LOK_ERROR_TRACK_OFF] = "the track is off",
        [LOK_ERROR_OVERCURRENT] = "overcurrent",
    };
    uint8_t out[LOK_OUTPUT_MAX];
    uint8_t in[256];

    while (session.state == LOK_BUSY) {
        if (port_interrupted()) {
            return false;
        }
        size_t length = lok_output(&session, out);
        int n = port_write(p, out, length) ? port_read(p, in, sizeof in, lok_wait(&session)) : -1;
        if (n < 0) {
            fputs("the port failed\n", stderr);
            return false;
        }
        if (n > 0) {
            lok_input(&session, in, (size_t)n);
        } else if (!port_interrupted()) {
            lok_timeout(&session);
        }
    }
    if (session.state != LOK_DONE) {
        fprintf(stderr, "%s\n", errors[session.state]);
    }
    return session.state == LOK_DONE && !port_interrupted();
}

/* Waits for silence; false on a failed port or Ctrl+C. */
static bool silence(port *p, uint32_t ms) {
    uint8_t in[256];
    int n;

    do {
        n = port_read(p, in, sizeof in, ms);
    } while (n > 0);
    return n == 0 && !port_interrupted();
}

static bool read_cv(port *p, int cv) {
    if (!(lok_service_begin(&session) && run(p) && lok_read_cv(&session, cv) && run(p))) {
        return false;
    }
    bool confirmed = session.cv.confirmed == LOK_YES;
    printf(confirmed ? "CV %d = %u\n" : "CV %d: not confirmed, the bits read %u\n", cv, (unsigned)session.cv.value);
    return lok_service_end(&session) && run(p) && confirmed;
}

static bool write_cv(port *p, int cv, uint8_t value) {
    if (!(lok_service_begin(&session) && run(p) && lok_write_cv(&session, cv, value) && run(p))) {
        return false;
    }
    /* commands: nothing to read back */
    bool command = cv == 7 || cv == 8;
    bool ok = (command ? session.cv.acknowledged : session.cv.confirmed) == LOK_YES;
    printf("CV %d = %u: %s\n", cv, (unsigned)value, !ok ? "not confirmed" : command ? "acknowledged" : "confirmed");
    return lok_service_end(&session) && run(p) && ok;
}

/* Off 1 s, main track on at 500 mA, 20 idles and the packet, repeating 3 s, off. */
static bool drive(port *p, const lok_packet *packet) {
    lok_packet packets[2] = { { 20, 0, 3, { 0xFF, 0x00, 0xFF } } };    /* idles */

    packets[1] = *packet;
    lok_track_off(&session);
    if (!(run(p) && silence(p, 1000) && lok_track(&session, LOK_MAIN, MAIN_MA) && run(p) && lok_dcc(&session, LOK_MAIN, packets, 2) && run(p))) {
        return false;
    }
    puts("sent, the track goes off in 3 s");
    fflush(stdout);
    if (!silence(p, 3000)) {
        return false;
    }
    lok_track_off(&session);
    return run(p);
}

static bool carry_out(port *p, action command, int cv, uint8_t value, const lok_packet *packet) {
    switch (command) {
    case READ:  return read_cv(p, cv);
    case WRITE: return write_cv(p, cv, value);
    case DRIVE: return drive(p, packet);
    default:    return false;
    }
}

static bool number(const char *text, int base, long min, long max, long *value) {
    char *end;

    *value = strtol(text, &end, base);
    return end != text && *end == '\0' && *value >= min && *value <= max;
}

int main(int argc, char **argv) {
    action command = NONE;
    long cv = 0, value = 0, byte = 0;
    lok_packet packet = { 4, 0, 0, { 0 } };     /* 4 times, then on repeat */

    /* checked before the port opens */
    if (argc == 4 && strcmp(argv[2], "read") == 0 && number(argv[3], 10, 1, 1024, &cv)) {
        command = READ;
    } else if (argc == 5 && strcmp(argv[2], "write") == 0 && number(argv[3], 10, 1, 1024, &cv) && number(argv[4], 10, 0, 255, &value)) {
        command = WRITE;
    } else if (argc >= 4 && argc <= 3 + LOK_PACKET_MAX && strcmp(argv[2], "drive") == 0) {
        command = DRIVE;
        for (int i = 3; i < argc; i++) {
            if (!number(argv[i], 16, 0, 255, &byte)) {
                command = NONE;
                break;
            }
            packet.bytes[packet.length++] = (uint8_t)byte;
        }
    }
    if (command == NONE) {
        fputs("usage: lok-check PORT read CV\n"
              "       lok-check PORT write CV VALUE\n"
              "       lok-check PORT drive BYTE...    (hex, the checksum included)\n", stderr);
        return 2;
    }

    port *p = port_open(argv[1]);
    if (!p) {
        return 1;
    }
    bool ok = lok_start(&session) && run(p) && carry_out(p, command, (int)cv, (uint8_t)value, &packet);
    if (!ok) {
        if (port_interrupted()) {
            fputs("interrupted\n", stderr);
        }
        port_clear_interrupt();         /* a second Ctrl+C gives up on the off */
        lok_track_off(&session);
        bool off = run(p);
        if (!off && !port_interrupted()) {
            lok_track_off(&session);    /* half a frame from a failed write may have taken in the first */
            off = run(p);
        }
        fputs(off ? "track off\n" : "the track may still be on\n", stderr);
    }
    port_close(p);
    return ok ? 0 : 1;
}
