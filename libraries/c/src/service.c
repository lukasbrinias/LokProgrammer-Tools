/* Copyright (c) 2026 Lukas Brinias
 * SPDX-License-Identifier: MIT
 *
 * CV work: procedures.md, sections 1 to 3, with RCN-216's direct-mode packets. */
#include "internal.h"

#define OFF_MS          1000    /* off before the programming track comes on */
#define PROGRAMMING_MA  400
#define POWER_ON_RESETS 28      /* 25 at power-on, 3 before the first command */
#define RUN_OUT_RESETS  13      /* 100 ms */
#define COMMAND_REPEAT  5
#define COMMAND_WINDOW  1       /* unknowns.md, section 3.6 */

/* Resets while the acknowledgement window runs. */
#define RESETS_AFTER_VERIFY     3       /* 50 ms */
#define RESETS_AFTER_WRITE      9       /* 100 ms */
#define RESETS_AFTER_CV_7_OR_8  126     /* 1 s */

/* RCN-216's first instruction bytes. */
#define VERIFY_BYTE 0x74
#define VERIFY_BIT  0x78
#define WRITE_BYTE  0x7C

static void send_resets(lok_session *session, uint8_t count) {
    static const uint8_t reset[] = { 0x00, 0x00, 0x00 };
    lok_send_dcc(session, LOK_PROGRAMMING, count, 0, reset, sizeof reset);
}

/* 5 times the instruction, listening, then resets through the window. */
static void send_command(lok_session *session, uint8_t instruction, uint8_t data, uint8_t resets) {
    unsigned number = session->own.cv - 1u;             /* CV 1 goes out as 0 */
    uint8_t packet[4];

    packet[0] = (uint8_t)(instruction | (number >> 8)); /* with the two high bits */
    packet[1] = (uint8_t)number;
    packet[2] = data;
    packet[3] = (uint8_t)(packet[0] ^ packet[1] ^ packet[2]);
    lok_send_dcc(session, LOK_PROGRAMMING, COMMAND_REPEAT, COMMAND_WINDOW, packet, sizeof packet);
    send_resets(session, resets);
}

static void next_begin(lok_session *session, uint8_t step) {
    switch (step) {
    case 0:
        lok_send_track_off(session);
        break;
    case 1:
        session->own.quiet_ms = OFF_MS;
        break;
    case 2:
        lok_send_track(session, LOK_PROGRAMMING, PROGRAMMING_MA);
        break;
    case 3:
        lok_send_detection(session);
        break;
    case 4:
        send_resets(session, POWER_ON_RESETS);
        break;
    default:
        session->own.service = true;
        lok_job_done(session);
        break;
    }
}

/* 8 "verify bit" asks "is bit n zero?", acknowledged if so; then "verify byte" checks the result. */
static void next_read(lok_session *session, uint8_t step) {
    if (step >= 1 && step <= 8 && !session->own.ack[0]) {
        session->cv.value |= (uint8_t)(1u << (step - 1));       /* the last step's answer */
    }
    if (step < 8) {
        send_command(session, VERIFY_BIT, (uint8_t)(0xE0 | step), RESETS_AFTER_VERIFY);
    } else if (step == 8) {
        send_command(session, VERIFY_BYTE, session->cv.value, RESETS_AFTER_VERIFY);
    } else {
        session->cv.confirmed = session->own.ack[0] ? LOK_YES : LOK_NO;
        lok_job_done(session);
    }
}

/* Write, then verify; CV 7 and 8 are commands, with 1 s to acknowledge and nothing to read back. */
static void next_write(lok_session *session, uint8_t step) {
    bool command = session->own.cv == 7 || session->own.cv == 8;

    if (step == 0) {
        send_command(session, WRITE_BYTE, session->cv.value, command ? RESETS_AFTER_CV_7_OR_8 : RESETS_AFTER_WRITE);
    } else if (step == 1) {
        session->cv.acknowledged = session->own.ack[0] ? LOK_YES : LOK_NO;
        if (command) {
            lok_job_done(session);
        } else {
            send_command(session, VERIFY_BYTE, session->cv.value, RESETS_AFTER_VERIFY);
        }
    } else {
        session->cv.confirmed = session->own.ack[0] ? LOK_YES : LOK_NO;
        lok_job_done(session);
    }
}

static void next_end(lok_session *session, uint8_t step) {
    switch (step) {
    case 0:
        send_resets(session, RUN_OUT_RESETS);
        break;
    case 1:
        lok_send_track_off(session);
        break;
    default:
        lok_job_done(session);
        break;
    }
}

void lok_service_next(lok_session *session) {
    uint8_t step = session->own.step++;

    switch (session->own.job) {
    case JOB_SERVICE_BEGIN:
        next_begin(session, step);
        break;
    case JOB_READ_CV:
        next_read(session, step);
        break;
    case JOB_WRITE_CV:
        next_write(session, step);
        break;
    default:
        next_end(session, step);
        break;
    }
}

bool lok_service_begin(lok_session *session) {
    if (!lok_job_begin(session, JOB_SERVICE_BEGIN)) {
        return false;
    }
    session->own.service = false;
    lok_job_next(session);
    return true;
}

/* Only in CV work: on the main track, service packets would reach every decoder. */
static bool begin_cv(lok_session *session, uint8_t job, int cv, uint8_t value) {
    if (!session->own.service || cv < 1 || cv > 1024 || !lok_job_begin(session, job)) {
        return false;
    }
    session->own.cv = (uint16_t)cv;
    session->cv.value = value;
    session->cv.acknowledged = LOK_NONE;
    session->cv.confirmed = LOK_NONE;
    lok_job_next(session);
    return true;
}

bool lok_read_cv(lok_session *session, int cv) {
    return begin_cv(session, JOB_READ_CV, cv, 0);
}

bool lok_write_cv(lok_session *session, int cv, uint8_t value) {
    return begin_cv(session, JOB_WRITE_CV, cv, value);
}

bool lok_service_end(lok_session *session) {
    if (!session->own.service || !lok_job_begin(session, JOB_SERVICE_END)) {
        return false;
    }
    session->own.service = false;
    lok_job_next(session);
    return true;
}
