/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Plays the commands of a sequence of tests/vectors to a core and compares its answers: seq, opcode and status. The
 * results depend on the device. skip: a command that the simulated device has to answer in another way. */
#ifndef ESPIQ_TEST_SEQUENCE_H
#define ESPIQ_TEST_SEQUENCE_H

#include <string.h>

#include "espiq/items.h"
#include "test.h"

typedef struct { uint32_t seq; uint16_t op, status; } answer_t;

static inline void play_sequence(const char *path, const char *skip, answer_t (*send)(const uint8_t *frame, size_t n))
{
    static char line[8192];
    static uint8_t bytes[4096];
    FILE *f = fopen(path, "r");
    CHECK(f != NULL);
    if (!f) return;
    answer_t a = {0};
    int answers = 0;
    while (fgets(line, sizeof line, f)) {
        strtok(line, " ");
        const char *name = strtok(NULL, " "), *hex = strtok(NULL, " \n");
        const bool command = !strncmp(name, "cmd_", 4);
        unsigned v;
        size_t n = 0;
        if ((!command && strncmp(name, "rsp_", 4)) || !strcmp(name + 4, skip)) continue;
        for (; sscanf(hex + 2 * n, "%2x", &v) == 1; n++) bytes[n] = (uint8_t)v;
        if (command) { a = send(bytes, n); continue; }
        CHECK_EQ(a.seq, espiq_get_u16(bytes + 4));
        CHECK_EQ(a.op, espiq_get_u16(bytes + 8));
        CHECK_EQ(a.status, espiq_get_u16(bytes + 10));
        answers++;
    }
    fclose(f);
    CHECK_EQ(answers, 8);
}

#endif
