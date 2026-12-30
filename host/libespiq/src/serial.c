/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#define _DEFAULT_SOURCE
#define _XOPEN_SOURCE 700
#include "serial.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/serial.h>
#endif

#include "espiq/espiq.h"
#include "serial_rate.h"

#ifndef ESPIQ_SYS_TTY              /* the tests put their own directories here */
#define ESPIQ_SYS_TTY "/sys/class/tty"
#define ESPIQ_DEV     "/dev"
#endif

#define VID_ESPRESSIF 0x303a
#define VID_SILABS    0x10c4
#define PID_CP210X    0xea60
#define VID_WCH       0x1a86
#define VID_FTDI      0x0403
#define PID_FT232R    0x6001
#define PID_FT232H    0x6014
#define PID_CH340     0x7523
#define PID_CH341     0x5523

static const struct { uint32_t rate; speed_t speed; } speeds[] = {
    {9600, B9600}, {19200, B19200}, {38400, B38400}, {57600, B57600}, {115200, B115200}, {230400, B230400},
#ifdef B3000000
    {460800, B460800}, {500000, B500000}, {576000, B576000}, {921600, B921600}, {1000000, B1000000},
    {1152000, B1152000}, {1500000, B1500000}, {2000000, B2000000}, {2500000, B2500000}, {3000000, B3000000},
#endif
};
#define SPEEDS (sizeof speeds / sizeof speeds[0])

static bool find_speed(uint32_t rate, speed_t *speed)
{
    for (size_t i = 0; i < SPEEDS; i++)
        if (speeds[i].rate == rate) { *speed = speeds[i].speed; return true; }
    return false;
}

static uint32_t rate_of(speed_t speed)
{
    for (size_t i = 0; i < SPEEDS; i++)
        if (speeds[i].speed == speed) return speeds[i].rate;
    return (uint32_t)speed;                       /* a C library whose constants are the rates themselves */
}

/* ---------- USB ids ---------- */

static bool read_id(const char *tty, const char *up, const char *file, uint16_t *id)
{
    char p[512], text[16];
    snprintf(p, sizeof p, ESPIQ_SYS_TTY "/%s/device/%s/%s", tty, up, file);
    FILE *f = fopen(p, "r");
    if (!f) return false;
    const bool ok = fgets(text, sizeof text, f) != NULL;
    fclose(f);
    if (ok) *id = (uint16_t)strtoul(text, NULL, 16);
    return ok;
}

/* The USB device is one level above the interface of a CDC port, and two above the port of a bridge. */
static void read_ids(const char *tty, uint16_t *vid, uint16_t *pid)
{
    static const char *const up[] = {"..", "../.."};
    *vid = *pid = 0;
    for (int i = 0; i < 2; i++)
        if (read_id(tty, up[i], "idVendor", vid) && read_id(tty, up[i], "idProduct", pid)) return;
    *vid = *pid = 0;
}

/* Position in the search, -1: not searched (2.2: hosts probe only ports with known ids). The chips of FTDI come last:
 * they are the most likely ones to belong to something else. */
static int search_rank(uint16_t vid, uint16_t pid)
{
    if (vid == VID_ESPRESSIF) return 0;
    if (vid == VID_SILABS && pid == PID_CP210X) return 1;
    if (vid == VID_WCH) return 2;
    if (vid == VID_FTDI && (pid == PID_FT232R || pid == PID_FT232H)) return 3;
    return -1;
}

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

int serial_describe(serial_port_t *p, const char *name)
{
    memset(p, 0, sizeof *p);
    snprintf(p->path, sizeof p->path, "%s", name);
    char *colon = strrchr(p->path, ':');
    if (colon && colon[1] && strspn(colon + 1, "0123456789") == strlen(colon + 1) && access(name, F_OK) != 0) {
        p->wanted[0] = (uint32_t)strtoul(colon + 1, NULL, 10);
        p->nwanted = 1;
        p->fixed = true;
        *colon = 0;
        if (!p->wanted[0]) return ESPIQ_E_BAUD;
    }
    read_ids(base_name(p->path), &p->vid, &p->pid);
    if (!p->vid) {                                /* a link such as /dev/serial/by-id/... */
        char *real = realpath(p->path, NULL);
        if (real) read_ids(base_name(real), &p->vid, &p->pid);
        free(real);
    }
    p->usb = p->vid == VID_ESPRESSIF;
    if (p->usb) return ESPIQ_E_OK;
    if (!p->fixed) {
        /* A CH340 is good for 2 Mbaud. A bridge that cannot do more says so (cp210x, ftdi_sio), or the change of the
         * rate fails. */
        static const uint32_t rates[] = {8000000, 6000000, 4000000, 3000000, 2000000, SERIAL_START_RATE};
        const int skip = p->vid == VID_WCH && (p->pid == PID_CH340 || p->pid == PID_CH341) ? 4 : 0;
        p->nwanted = (int)(sizeof rates / sizeof rates[0]) - skip;
        memcpy(p->wanted, rates + skip, (size_t)p->nwanted * sizeof rates[0]);
    }
    return ESPIQ_E_OK;
}

int serial_list(char (*paths)[ESPIQ_PORT_LEN], int max)
{
    struct { int rank; char name[ESPIQ_PORT_LEN - sizeof ESPIQ_DEV]; } found[32], one;
    const int cap = sizeof found / sizeof found[0];
    int n = 0;
    DIR *dir = opendir(ESPIQ_SYS_TTY);
    struct dirent *e;
    while (dir && n < cap && (e = readdir(dir))) {
        uint16_t vid, pid;
        if (strncmp(e->d_name, "ttyACM", 6) && strncmp(e->d_name, "ttyUSB", 6)) continue;
        if (strlen(e->d_name) >= sizeof one.name) continue;
        read_ids(e->d_name, &vid, &pid);
        one.rank = search_rank(vid, pid);
        if (one.rank < 0) continue;
        strcpy(one.name, e->d_name);
        int i = n++;
        for (; i > 0 && (found[i - 1].rank > one.rank ||
                         (found[i - 1].rank == one.rank && strcmp(found[i - 1].name, one.name) > 0)); i--)
            found[i] = found[i - 1];
        found[i] = one;
    }
    if (dir) closedir(dir);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) snprintf(paths[i], ESPIQ_PORT_LEN, ESPIQ_DEV "/%s", found[i].name);
    return n;
}

/* ---------- the open port ---------- */

/* The lock keeps two ESPIQ programs from reading each other's frames; it ends with the descriptor.
 * HUPCL off, so closing the port does not reset a board. */
int serial_open(serial_port_t *p)
{
    const int fd = open(p->path, O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return errno == EBUSY ? ESPIQ_E_BUSY : ESPIQ_E_IO;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const int r = errno == EWOULDBLOCK ? ESPIQ_E_BUSY : ESPIQ_E_IO;
        close(fd);
        return r;
    }
    if (tcgetattr(fd, &p->before) != 0) { close(fd); return ESPIQ_E_IO; }
    struct termios t = p->before;
    speed_t speed = B115200;                      /* no effect on USB CDC */
    if (!p->usb) find_speed(SERIAL_START_RATE, &speed);
    cfmakeraw(&t);
    t.c_cflag &= ~(tcflag_t)(HUPCL | CRTSCTS | CSTOPB);
    t.c_cflag |= CLOCAL | CREAD;
    cfsetispeed(&t, speed);
    cfsetospeed(&t, speed);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSANOW, &t) != 0) { close(fd); return ESPIQ_E_IO; }
    tcflush(fd, TCIOFLUSH);
    return fd;
}

int serial_set_rate(int fd, uint32_t rate)
{
    uint32_t real;
    speed_t speed;
    if (find_speed(rate, &speed)) {
        struct termios t;
        if (tcgetattr(fd, &t) != 0) return ESPIQ_E_IO;
        cfsetispeed(&t, speed);
        cfsetospeed(&t, speed);
        if (tcsetattr(fd, TCSANOW, &t) != 0) return errno == EINVAL ? ESPIQ_E_BAUD : ESPIQ_E_IO;
        if (tcgetattr(fd, &t) != 0) return ESPIQ_E_IO;
        real = rate_of(cfgetospeed(&t));
    } else {
        const int e = serial_any_rate(fd, rate, &real);
        if (e) return e == -EINVAL ? ESPIQ_E_BAUD : ESPIQ_E_IO;
    }
    /* A driver that cannot do the rate takes the nearest one and reports that (cp210x: at most 921600). */
    const uint32_t off = real > rate ? real - rate : rate - real;
    return off > rate / 50 ? ESPIQ_E_BAUD : ESPIQ_E_OK;
}

/* An FTDI collects received bytes for 16 ms by default: too long for commands and for TX credit. And its memory is
 * small: with flow control it stops the device by RTS# instead of losing bytes. Then it also obeys its input CTS#,
 * which is active only if somebody wired it. */
void serial_tune(serial_port_t *p, int fd)
{
#ifdef __linux__
    struct serial_struct s;
    struct termios t;
    int lines;
    if (p->vid != VID_FTDI) return;
    if (ioctl(fd, TIOCGSERIAL, &s) == 0) {
        s.flags |= ASYNC_LOW_LATENCY;
        ioctl(fd, TIOCSSERIAL, &s);
    }
    if (ioctl(fd, TIOCMGET, &lines) != 0 || !(lines & TIOCM_CTS) || tcgetattr(fd, &t) != 0) return;
    t.c_cflag |= CRTSCTS;
    if (tcsetattr(fd, TCSANOW, &t) != 0 || p->fixed || p->pid != PID_FT232H || p->nwanted == SERIAL_RATES) return;
    memmove(p->wanted + 1, p->wanted, (size_t)p->nwanted++ * sizeof p->wanted[0]);
    p->wanted[0] = 12000000;
#else
    (void)p;
    (void)fd;
#endif
}

void serial_give_back(const serial_port_t *p, int fd)
{
    tcflush(fd, TCIOFLUSH);
    if (!p->usb) tcsetattr(fd, TCSANOW, &p->before);
    close(fd);
}

/* ---------- the link ---------- */

static int wait_for(int fd, bool output, int timeout_ms)
{
    fd_set s;
    FD_ZERO(&s);
    FD_SET(fd, &s);
    struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = timeout_ms % 1000 * 1000};
    const int r = select(fd + 1, output ? NULL : &s, output ? &s : NULL, NULL, &tv);
    return r < 0 && errno != EINTR ? ESPIQ_E_IO : r > 0;
}

static long link_write(link_t *l, const uint8_t *p, size_t n, int timeout_ms)
{
    ssize_t w = write(l->fd, p, n);
    if (w > 0) return w;
    if (w < 0 && errno != EINTR && errno != EAGAIN) return ESPIQ_E_IO;
    const int r = wait_for(l->fd, true, timeout_ms);
    return r < 0 ? r : 0;
}

static long link_read(link_t *l, const uint8_t **data, int timeout_ms)
{
    const int r = wait_for(l->fd, false, timeout_ms);
    if (r <= 0) return r;
    const ssize_t n = read(l->fd, l->chunk, sizeof l->chunk);
    if (!n) return ESPIQ_E_IO;                   /* readable and yet nothing there: the port is gone */
    if (n < 0) return errno == EAGAIN || errno == EINTR ? 0 : ESPIQ_E_IO;
    *data = l->chunk;
    return n;
}

static void link_drop_output(link_t *l) { tcflush(l->fd, TCOFLUSH); }
static void link_close(link_t *l) { close(l->fd); }

void serial_link(link_t *l, int fd)
{
    static const link_ops_t ops = {link_write, link_read, NULL, NULL, link_drop_output, link_close};
    l->ops = &ops;
    l->fd = fd;
}
