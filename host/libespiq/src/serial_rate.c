/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Any baud rate, on Linux: its constants end at 4 Mbaud. A file of its own: the kernel's header does not go together
 * with termios.h. */
#include <errno.h>

#include "serial_rate.h"

#ifdef __linux__
#include <asm/termbits.h>
#include <sys/ioctl.h>

int serial_any_rate(int fd, uint32_t rate, uint32_t *real)
{
    struct termios2 t;
    if (ioctl(fd, TCGETS2, &t) != 0) return -errno;
    t.c_cflag &= ~(tcflag_t)(CBAUD | CBAUD << IBSHIFT);
    t.c_cflag |= BOTHER | BOTHER << IBSHIFT;
    t.c_ispeed = t.c_ospeed = rate;
    if (ioctl(fd, TCSETS2, &t) != 0 || ioctl(fd, TCGETS2, &t) != 0) return -errno;
    *real = t.c_ospeed;
    return 0;
}
#else
int serial_any_rate(int fd, uint32_t rate, uint32_t *real)
{
    (void)fd;
    (void)rate;
    (void)real;
    return -EINVAL;
}
#endif
