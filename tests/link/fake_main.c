/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The simulated device as a program, to try the host tools without a board:
 *     build/hostside/fake_device [baud] [boot ms]      prints its port, runs until Ctrl-C
 *     build/hostside/espiq -p PORT bench
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "fake_device.h"

int main(int argc, char **argv)
{
    fake_config_t c = {.baud = argc > 1 ? (uint32_t)atol(argv[1]) : 921600, .fastest = 3000000,
                       .boot_ms = argc > 2 ? atoi(argv[2]) : 0};
    fake_t *f = fake_start(&c);
    printf("%s\n", fake_path(f));
    fflush(stdout);
    for (;;) pause();
}
