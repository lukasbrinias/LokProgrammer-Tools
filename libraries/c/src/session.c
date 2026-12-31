/* Copyright (c) 2026 Lukas Brinias
 * SPDX-License-Identifier: MIT
 *
 * Jobs and their steps: a step is 1 to 8 frames, each answered, or a silence. */
#include <string.h>

#include "internal.h"

#define REPLY_MS   3000     /* longer for long packets */
#define PROBE_MS   250      /* procedures.md, section 5 */
#define DRAIN_MS   5000
#define PROBES     10
#define TRACK_LAST 0x19     /* ends every 10 that switches on (unknowns.md, section 1.4) */

/* lok_start's own.step, once next_start has queued that step. */
enum { CLEARING = 1, PROBING, DRAINING, ASKING };

/* Frames. */

static void send(lok_session *session, const uint8_t *payload, size_t length) {
    memcpy(session->own.payload[session->own.count], payload, length);
    session->own.length[session->own.count] = (uint8_t)length;
    session->own.count++;
}

static void send_query(lok_session *session, uint8_t index) {
    const uint8_t query[] = { COMMAND_QUERY, index };
    send(session, query, sizeof query);
}

void lok_send_track_off(lok_session *session) {
    static const uint8_t off[] = { COMMAND_TRACK, 0x00, 0x00, 0x00, 0x00 };
    send(session, off, sizeof off);
}

void lok_send_track(lok_session *session, lok_mode mode, int milliamps) {
    /* 10, the mode, 00, the current in steps of 10 mA, 19. */
    const uint8_t on[] = {
        COMMAND_TRACK, mode == LOK_MAIN ? 0x01 : 0x02, 0x00, (uint8_t)(milliamps / 10), TRACK_LAST
    };
    send(session, on, sizeof on);
}

void lok_send_detection(lok_session *session) {
    static const uint8_t detection[] = { COMMAND_DETECTION, 0x01, 0x0C, 0x05 };   /* section 6.3.4 */
    send(session, detection, sizeof detection);
}

void lok_send_dcc(lok_session *session, lok_mode mode, uint8_t repeat, uint8_t window, const uint8_t *packet, size_t length) {
    /* Section 6.5: half-bit µs of 1 and 0, unknown (unknowns.md, section 3.1), mode. */
    static const uint8_t settings[2][4] = {
        { 0x3A, 0x74, 0x14, 0x01 },         /* LOK_MAIN */
        { 0x3A, 0x64, 0x12, 0x02 },         /* LOK_PROGRAMMING */
    };
    uint8_t payload[LOK_PAYLOAD_MAX];

    payload[0] = COMMAND_DCC;
    memcpy(payload + 1, settings[mode], 4);
    payload[5] = repeat;
    payload[6] = window;
    memcpy(payload + 7, packet, length);
    send(session, payload, 7 + length);
}

/* Jobs. */

bool lok_job_begin(lok_session *session, uint8_t job) {
    if (session->state == LOK_BUSY) {
        return false;
    }
    session->state = LOK_BUSY;
    session->own.job = job;
    session->own.step = 0;
    session->own.count = 0;
    session->own.sent = false;
    session->own.quiet_ms = 0;
    return true;
}

void lok_job_done(lok_session *session) {
    session->state = LOK_DONE;
}

static void fail(lok_session *session, lok_state error) {
    session->state = error;
    session->own.service = false;           /* CV work starts over */
}

static void next_start(lok_session *session) {
    switch (session->own.step++) {
    case 0:                                 /* clear what is owed */
        session->own.quiet_ms = PROBE_MS;
        break;
    case 1:                                 /* probe */
        session->own.tries = 1;
        send_query(session, 0);
        break;
    case 2:                                 /* the answer was late: drain */
        session->own.quiet_ms = DRAIN_MS;
        break;
    default:                                /* ask once more */
        send_query(session, 0);
        break;
    }
}

void lok_job_next(lok_session *session) {
    session->own.count = 0;
    session->own.sent = false;

    switch (session->own.job) {
    case JOB_START:
        next_start(session);
        break;
    case JOB_QUERY:
        if (session->own.step < 9) {
            send_query(session, session->own.step++);
        } else {
            lok_job_done(session);
        }
        break;
    case JOB_TRACK:
    case JOB_ACKNOWLEDGEMENT:
    case JOB_DCC:
    case JOB_MOTOROLA:
        lok_job_done(session);              /* their one step is queued as they begin */
        break;
    default:
        lok_service_next(session);
        break;
    }
}

bool lok_start(lok_session *session) {
    if (!lok_job_begin(session, JOB_START)) {
        return false;
    }
    session->own.service = false;
    lok_job_next(session);
    return true;
}

bool lok_query(lok_session *session) {
    if (!lok_job_begin(session, JOB_QUERY)) {
        return false;
    }
    memset(session->answers, 0, sizeof session->answers);
    lok_job_next(session);
    return true;
}

void lok_track_off(lok_session *session) {
    session->state = LOK_DONE;              /* takes over: a running job is dropped */
    lok_job_begin(session, JOB_TRACK);
    session->own.service = false;
    lok_send_track_off(session);
}

bool lok_track(lok_session *session, lok_mode mode, int milliamps) {
    int most = mode == LOK_MAIN ? 1120 : 400;       /* section 6.3.3 */

    if (mode != LOK_MAIN && mode != LOK_PROGRAMMING) {
        return false;
    }
    if (milliamps < 0 || milliamps > most || milliamps % 10 != 0) {
        return false;
    }
    if (!lok_job_begin(session, JOB_TRACK)) {
        return false;
    }
    session->own.service = false;
    lok_send_track(session, mode, milliamps);
    return true;
}

bool lok_acknowledgement(lok_session *session) {
    if (!lok_job_begin(session, JOB_ACKNOWLEDGEMENT)) {
        return false;
    }
    lok_send_detection(session);
    return true;
}

bool lok_dcc(lok_session *session, lok_mode mode, const lok_packet *packets, size_t count) {
    if ((mode != LOK_MAIN && mode != LOK_PROGRAMMING) || count < 1 || count > 8) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        /* A repeat of 0 is unknown (unknowns.md, section 3.3). */
        if (packets[i].repeat == 0 || packets[i].length < 1 || packets[i].length > LOK_PACKET_MAX) {
            return false;
        }
    }
    if (!lok_job_begin(session, JOB_DCC)) {
        return false;
    }
    for (size_t i = 0; i < 8; i++) {
        session->acks[i] = LOK_NONE;
    }
    for (size_t i = 0; i < count; i++) {
        lok_send_dcc(session, mode, packets[i].repeat, packets[i].window, packets[i].bytes, packets[i].length);
    }
    return true;
}

bool lok_motorola(lok_session *session, const uint8_t packet[3]) {
    /* 30, ESU's six bytes (unknowns.md, section 4), the packet. */
    uint8_t payload[10] = { COMMAND_MOTOROLA, 0x1A, 0xB6, 0x14, 0x0A, 0x02, 0x12 };

    if (!lok_job_begin(session, JOB_MOTOROLA)) {
        return false;
    }
    memcpy(payload + 7, packet, 3);
    send(session, payload, sizeof payload);
    return true;
}

/* The loop. */

/* Longest track time of a frame, in ms; only 34 takes long: per repeat, 21 ones (116 µs), 9 bits a byte (232 µs), the window (2,4 ms a step). */
static uint32_t track_ms(const uint8_t *payload, uint8_t length) {
    if (payload[0] != COMMAND_DCC) {
        return 0;
    }
    uint32_t repeat = payload[5];
    uint32_t window = payload[6];
    uint32_t bytes = length - 7u;
    return repeat * (21 * 116 + bytes * 9 * 232 + window * 2400) / 1000;
}

size_t lok_output(lok_session *session, uint8_t bytes[LOK_OUTPUT_MAX]) {
    size_t n = 0;

    if (session->state != LOK_BUSY || session->own.sent) {
        return 0;
    }
    session->own.first = session->sequence;
    session->own.replies = 0;
    session->own.error = LOK_DONE;
    session->own.short_reply = false;
    for (uint8_t i = 0; i < session->own.count; i++) {
        n += lok_frame_build(bytes + n, LOK_OUTPUT_MAX - n, session->sequence, session->own.payload[i], session->own.length[i]);
        session->sequence = (uint8_t)((session->sequence + 1) % 0x7F);  /* 7E, then 00 */
        session->own.owed_ms += track_ms(session->own.payload[i], session->own.length[i]);
    }
    session->own.sent = session->own.count > 0;
    return n;
}

uint32_t lok_wait(const lok_session *session) {
    if (session->state != LOK_BUSY) {
        return 0;
    }
    if (session->own.quiet_ms) {
        return session->own.quiet_ms;
    }
    if (session->own.job == JOB_START) {
        return PROBE_MS;
    }
    /* after the packets queued before it */
    uint32_t track = session->own.owed_ms + 1000;
    return track > REPLY_MS ? track : REPLY_MS;
}

/* During lok_start, anything answers 02 00. */
static void start_reply(lok_session *session) {
    bool ours = session->own.in_length >= 1 && session->own.in[0] == session->own.first;

    if (session->own.step == PROBING && (session->own.tries > 1 || !ours)) {
        lok_job_next(session);          /* perhaps owed from before, with our number: drain */
    } else if (ours && session->own.in_length >= 3 && session->own.in[2] == 0x00) {
        session->own.owed_ms = 0;
        lok_job_done(session);
    } else {
        fail(session, LOK_ERROR_REPLY);
    }
}

/* The step keeps its first error. */
static void judge(lok_session *session, uint8_t i) {
    const uint8_t *reply = session->own.in;         /* number, status, result, data */
    const uint8_t *frame = session->own.payload[i];
    bool packet = frame[0] == COMMAND_DCC || frame[0] == COMMAND_MOTOROLA;
    lok_state error = LOK_DONE;

    if (session->own.in_length < 3 || session->own.in_length > sizeof session->own.in) {
        error = LOK_ERROR_REPLY;                    /* no result byte, or too long */
    } else if (packet && (reply[1] & 0x08)) {
        error = LOK_ERROR_OVERCURRENT;              /* status 09, whatever the result */
    } else if (packet && reply[2] == 0x04 && !(reply[1] & 0x0A)) {
        error = LOK_ERROR_TRACK_OFF;                /* refused, no packet since it came on */
    } else if (frame[0] == COMMAND_QUERY) {
        if (reply[2] != 0x00 || session->own.in_length < 7) {
            error = LOK_ERROR_REPLY;                /* not the four bytes asked for */
        }
    } else if (reply[2] != 0x00) {
        error = LOK_ERROR_REFUSED;
    }

    if (error != LOK_DONE) {
        if (session->own.error == LOK_DONE) {
            session->own.error = error;
        }
    } else if (frame[0] == COMMAND_QUERY) {
        memcpy(session->answers[frame[1]], reply + 3, 4);
    } else if (frame[0] == COMMAND_DCC && frame[6] != 0) {      /* a listening window */
        if (session->own.in_length < 4) {
            session->own.short_reply = true;
        } else {
            session->own.ack[i] = reply[3] != 0x00;
        }
    }
}

/* Every reply of the step is in. */
static void step_over(lok_session *session) {
    session->own.owed_ms = 0;           /* in order: nothing older is left */
    if (session->own.error != LOK_DONE) {
        fail(session, session->own.error);
        return;
    }
    if (session->own.short_reply) {
        fail(session, LOK_ERROR_REPLY);
        return;
    }
    if (session->own.job == JOB_DCC) {
        for (uint8_t i = 0; i < session->own.count; i++) {
            if (session->own.payload[i][6] != 0) {
                session->acks[i] = session->own.ack[i] ? LOK_YES : LOK_NO;
            }
        }
    }
    lok_job_next(session);
}

static void reply(lok_session *session) {
    if (session->state != LOK_BUSY || !session->own.sent) {
        return;                         /* no reply is awaited */
    }
    if (session->own.job == JOB_START) {
        start_reply(session);
        return;
    }
    /* Replies come in order; skip older numbers. */
    uint8_t i = session->own.replies;
    if (session->own.in_length < 1 || session->own.in[0] != (session->own.first + i) % 0x7F) {
        return;
    }
    judge(session, i);
    if (++session->own.replies == session->own.count) {
        step_over(session);
    }
}

void lok_input(lok_session *session, const uint8_t *bytes, size_t length) {
    for (size_t i = 0; i < length; i++) {
        if (session->own.quiet_ms) {
            return;                     /* discarded, and the silence starts over */
        }
        switch (lok_frame_read(session, bytes[i])) {
        case FRAME_REPLY:
            reply(session);
            break;
        case FRAME_FOREIGN:
            if (session->state == LOK_BUSY && session->own.sent) {
                fail(session, LOK_ERROR_REPLY);
            }
            break;
        default:
            break;
        }
    }
}

void lok_timeout(lok_session *session) {
    lok_frame_reset(session);
    if (session->state != LOK_BUSY) {
        return;
    }
    if (session->own.quiet_ms) {        /* the silence is over */
        session->own.quiet_ms = 0;
        lok_job_next(session);
    } else if (!session->own.sent) {
        return;                         /* no frame has left, so none is late */
    } else if (session->own.job == JOB_START && session->own.step == PROBING && session->own.tries < PROBES) {
        session->own.tries++;           /* the first frame after opening may go unanswered */
        session->own.count = 0;
        session->own.sent = false;
        send_query(session, 0);
    } else {
        fail(session, LOK_ERROR_TIMEOUT);
    }
}
