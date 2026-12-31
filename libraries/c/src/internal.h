/* Copyright (c) 2026 Lukas Brinias
 * SPDX-License-Identifier: MIT
 *
 * Shared by the library's files. */
#ifndef LOK_INTERNAL_H
#define LOK_INTERNAL_H

#include "lokprogrammer.h"

/* own.job */
enum {
    JOB_START, JOB_QUERY, JOB_TRACK, JOB_ACKNOWLEDGEMENT, JOB_DCC, JOB_MOTOROLA,
    JOB_SERVICE_BEGIN, JOB_READ_CV, JOB_WRITE_CV, JOB_SERVICE_END
};

/* The commands the library sends (section 6.3). */
enum {
    COMMAND_QUERY = 0x02,
    COMMAND_TRACK = 0x10,
    COMMAND_DETECTION = 0x14,
    COMMAND_MOTOROLA = 0x30,
    COMMAND_DCC = 0x34
};

/* frame.c */
typedef enum {
    FRAME_MORE,                 /* not over yet */
    FRAME_REPLY,                /* own.in holds a reply */
    FRAME_FOREIGN               /* a frame not from the device */
} frame_result;

frame_result lok_frame_read(lok_session *session, uint8_t byte);
void lok_frame_reset(lok_session *session);         /* drops a half-read reply */

/* session.c: lok_job_next queues each step of a job. */
bool lok_job_begin(lok_session *session, uint8_t job);      /* false if one is running */
void lok_job_next(lok_session *session);
void lok_job_done(lok_session *session);

/* Each adds one frame to the step being queued. */
void lok_send_track_off(lok_session *session);
void lok_send_track(lok_session *session, lok_mode mode, int milliamps);
void lok_send_detection(lok_session *session);
void lok_send_dcc(lok_session *session, lok_mode mode, uint8_t repeat, uint8_t window, const uint8_t *packet, size_t length);

/* service.c */
void lok_service_next(lok_session *session);

#endif
