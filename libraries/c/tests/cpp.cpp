/* Copyright (c) 2026 Lukas Brinias
 * SPDX-License-Identifier: MIT
 *
 * The header compiles as C++, and the library links. */
#include "lokprogrammer.h"

int main() {
    lok_session session = {};
    uint8_t out[LOK_OUTPUT_MAX];

    /* 7F 7F 01 00 02 00 81 */
    return lok_query(&session) && lok_output(&session, out) == 7 ? 0 : 1;
}
