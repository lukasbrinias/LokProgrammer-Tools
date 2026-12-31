/* Copyright (c) 2026 Lukas Brinias
 * SPDX-License-Identifier: MIT
 *
 * The data link: protocol.md, section 5. */
#include "internal.h"

#define FRAME_START 0x7F    /* twice: a frame begins */
#define ESCAPE      0x80    /* the next byte is data */
#define FRAME_END   0x81    /* the frame ends */
#define FROM_HOST   0x01    /* the direction: the host sends */
#define FROM_DEVICE 0x02
#define SEQUENCE_MAX 0x7E   /* so it never needs an escape */

/* own.reader: where lok_frame_read is in a frame. */
enum { SEEK_START, SEEK_SECOND_START, DIRECTION, BODY, ESCAPED };

static bool must_escape(uint8_t byte) {
    return byte == FRAME_START || byte == ESCAPE || byte == FRAME_END;
}

size_t lok_frame_build(uint8_t *frame, size_t capacity, uint8_t sequence, const uint8_t *payload, size_t length) {
    if (sequence > SEQUENCE_MAX || length == 0) {
        return 0;
    }
    /* Count first: a frame that does not fit leaves the buffer alone; 5 is starts, direction, number, end. */
    size_t size = length + 5;
    for (size_t i = 0; i < length; i++) {
        if (must_escape(payload[i])) {
            size++;
        }
    }
    if (size > capacity) {
        return 0;
    }

    size_t n = 0;
    frame[n++] = FRAME_START;
    frame[n++] = FRAME_START;
    frame[n++] = FROM_HOST;
    frame[n++] = sequence;
    for (size_t i = 0; i < length; i++) {
        if (must_escape(payload[i])) {
            frame[n++] = ESCAPE;
        }
        frame[n++] = payload[i];
    }
    frame[n++] = FRAME_END;
    return n;
}

void lok_frame_reset(lok_session *session) {
    session->own.reader = SEEK_START;
}

/* Past the buffer a byte is counted once, so a long reply shows as too long. */
static void store(lok_session *session, uint8_t byte) {
    if (session->own.in_length < sizeof session->own.in) {
        session->own.in[session->own.in_length] = byte;
    }
    if (session->own.in_length <= sizeof session->own.in) {
        session->own.in_length++;
    }
}

frame_result lok_frame_read(lok_session *session, uint8_t byte) {
    switch (session->own.reader) {
    case SEEK_START:
        if (byte == FRAME_START) {
            session->own.reader = SEEK_SECOND_START;
        }
        break;
    case SEEK_SECOND_START:
        session->own.reader = byte == FRAME_START ? DIRECTION : SEEK_START;
        break;
    case DIRECTION:
        if (byte == FRAME_START) {
            break;                      /* a stray 7F just before the start */
        }
        if (byte != FROM_DEVICE) {
            session->own.reader = SEEK_START;
            return FRAME_FOREIGN;
        }
        session->own.reader = BODY;
        session->own.in_length = 0;
        break;
    case BODY:
        if (byte == FRAME_END) {
            session->own.reader = SEEK_START;
            return FRAME_REPLY;
        }
        if (byte == ESCAPE) {
            session->own.reader = ESCAPED;
        } else {
            store(session, byte);       /* a bare 7F is data too (section 5) */
        }
        break;
    default:                            /* ESCAPED */
        store(session, byte);
        session->own.reader = BODY;
        break;
    }
    return FRAME_MORE;
}
