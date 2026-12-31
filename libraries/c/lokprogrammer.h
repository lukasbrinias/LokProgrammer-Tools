/* Copyright (c) 2026 Lukas Brinias
 * SPDX-License-Identifier: MIT
 *
 * Talks to an ESU LokProgrammer. It never opens a port and never waits — sans-I/O.
 *
 * Declare a session, start one job at a time, and run this until the job is over:
 *     while (session.state == LOK_BUSY) {
 *         size_t length = lok_output(&session, out);       // often 0
 *         write out to the port;
 *         wait up to lok_wait(&session) ms for bytes;
 *         none came:  lok_timeout(&session);
 *         some came:  lok_input(&session, in, how_many);
 *     }
 *
 * Section numbers are those of docs/protocol.md.
 *
 * Pointers are not checked: none may be NULL, and buffers must be as large as stated.
 * Calls copy what they are given. Use a session from one thread at a time. */
#ifndef LOKPROGRAMMER_H
#define LOKPROGRAMMER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOK_PACKET_MAX  16                              /* bytes of a DCC packet */
#define LOK_PAYLOAD_MAX (7 + LOK_PACKET_MAX)            /* of a frame */
#define LOK_OUTPUT_MAX  (8 * (5 + 2 * LOK_PAYLOAD_MAX)) /* 8 frames, all escaped */

typedef enum {
    LOK_DONE,                   /* or nothing started */
    LOK_BUSY,
    LOK_ERROR_TIMEOUT,          /* no reply */
    LOK_ERROR_REPLY,            /* unusable reply */
    LOK_ERROR_REFUSED,          /* frame refused */
    LOK_ERROR_TRACK_OFF,        /* packet sent with the track off */
    LOK_ERROR_OVERCURRENT       /* the device switched the track off */
} lok_state;

typedef enum { LOK_MAIN, LOK_PROGRAMMING } lok_mode;

/* Acknowledged? LOK_NONE (not asked) is not 0: compare with LOK_YES. */
typedef enum { LOK_NO, LOK_YES, LOK_NONE } lok_answer;

/* A DCC packet, checksum included. */
typedef struct {
    uint8_t repeat;             /* 1 to 255 */
    uint8_t window;             /* acknowledgement window; 0: none */
    uint8_t length;             /* 1 to LOK_PACKET_MAX */
    uint8_t bytes[LOK_PACKET_MAX];
} lok_packet;

/* Set to {0} ({} in C++); keep it while the port is open.
 * Read state at any time and the results once the job is over; write to no field.
 * Do not copy a session in use: the device knows one count of frames.
 * own is private: not to be read either, and it may change with any version. */
typedef struct {
    lok_state  state;
    uint8_t    sequence;        /* of the next frame */
    uint8_t    answers[9][4];   /* lok_query: 02 00 to 02 08 */
    lok_answer acks[8];         /* lok_dcc: one per packet */

    /* LOK_DONE does not mean a decoder answered.
     * Trust a read value only if confirmed is LOK_YES: an empty track reads 255.
     * CV 7 and 8 cannot be read back: after a write, check acknowledged. */
    struct {
        uint8_t    value;
        lok_answer acknowledged;    /* the write was taken */
        lok_answer confirmed;       /* the CV holds value */
    } cv;

    /* Private. */
    struct {
        uint8_t  job, step;
        uint8_t  tries;         /* queries sent by lok_start */
        bool     service;       /* in CV work */
        uint16_t cv;
        uint16_t quiet_ms;      /* silence being waited for */
        uint32_t owed_ms;       /* track time of unanswered frames, at most */

        /* The current step's frames and replies. */
        uint8_t   count;
        bool      sent;
        uint8_t   first;        /* sequence number */
        uint8_t   replies;
        lok_state error;        /* first one reported */
        bool      short_reply;  /* acknowledgement byte missing */
        bool      ack[8];
        uint8_t   length[8];
        uint8_t   payload[8][LOK_PAYLOAD_MAX];

        /* frame.c: the reply being read. */
        uint8_t reader;
        uint8_t in_length;      /* one more than fits: too long */
        uint8_t in[16];         /* sequence number, status, result, data */
    } own;
} lok_session;

/* Frames a payload (section 5) and returns the frame's length.
 * 0, with nothing written: sequence over 7E, no payload, or a frame over capacity. The buffers must not overlap. */
size_t lok_frame_build(uint8_t *frame, size_t capacity, uint8_t sequence, const uint8_t *payload, size_t length);

/* Jobs return false if refused, with nothing sent: bad argument, or a job is running. */

/* First job on a new port: discards old replies, waits for the device, leaves the track as it is. */
bool lok_start(lok_session *session);

/* Queries 02 00 to 02 08 into answers (section 6.3.2). */
bool lok_query(lok_session *session);

/* Track off, at any time: takes over from a running job, after the frames already sent. */
void lok_track_off(lok_session *session);

/* Track on, in steps of 10: main up to 1120, programming up to 400; refused while on (section 6.3.3). */
bool lok_track(lok_session *session, lok_mode mode, int milliamps);

/* Acknowledgement detection, needed for reading (section 6.3.4). */
bool lok_acknowledgement(lok_session *session);

/* 1 to 8 packets: the device repeats the last one until the next arrives (section 6.5.3). */
bool lok_dcc(lok_session *session, lok_mode mode, const lok_packet *packets, size_t count);

/* One MM2 packet (section 6.4). */
bool lok_motorola(lok_session *session, const uint8_t packet[3]);

/* CV work (docs/procedures.md, sections 1 to 3): begin, read and write, end, which switches the track off; a track call or a failed job ends it too. */
bool lok_service_begin(lok_session *session);
bool lok_read_cv(lok_session *session, int cv);                     /* 1 to 1024 */
bool lok_write_cv(lok_session *session, int cv, uint8_t value);
bool lok_service_end(lok_session *session);

/* The loop. */

/* Frames to write to the port, often none. Write all of it: the device takes what follows half a frame as the rest of it (section 5).
 * So if a write fails, send lok_track_off, and once more if no answer comes. */
size_t lok_output(lok_session *session, uint8_t bytes[LOK_OUTPUT_MAX]);

/* Time to wait for bytes before lok_timeout. */
uint32_t lok_wait(const lok_session *session);

/* Bytes from the port. */
void lok_input(lok_session *session, const uint8_t *bytes, size_t length);

/* lok_wait's time passed with nothing. */
void lok_timeout(lok_session *session);

#ifdef __cplusplus
}
#endif

#endif
