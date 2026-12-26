// SPDX-License-Identifier: AGPL-3.0-or-later
/* TCP server (one client, a new one replaces it, 127.0.0.1 only) and PTY. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>

#include "sim.h"

#define OUT_SIZE 8192u
#define RESERVE 1024u /* kept free for solicited frames, see spinel_write_t */

typedef struct {
    int fd;
    size_t len;
    uint8_t out[OUT_SIZE];
} port_t;

static int listener = -1;
static port_t tcp = {.fd = -1}, pty = {.fd = -1};
static int pty_slave = -1; /* held open, or the settings are lost and reads give an error */
static char pty_link[PATH_MAX];

static void nonblock(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }

bool transport_active(void) { return listener >= 0 || pty.fd >= 0; }

bool transport_open_tcp(uint16_t port)
{
    signal(SIGPIPE, SIG_IGN);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t n = sizeof a;
    const int one = 1;
    listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0)
        return false;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(listener, (struct sockaddr *)&a, sizeof a) || listen(listener, 1) ||
        getsockname(listener, (struct sockaddr *)&a, &n)) {
        perror("tcp");
        return false;
    }
    nonblock(listener);
    printf("listening on tcp://127.0.0.1:%u\n", ntohs(a.sin_port));
    fflush(stdout);
    return true;
}

bool transport_open_pty(const char *path)
{
    pty.fd = posix_openpt(O_RDWR | O_NOCTTY);
    const char *name;
    if (pty.fd < 0 || grantpt(pty.fd) || unlockpt(pty.fd) || !(name = ptsname(pty.fd)) ||
        (pty_slave = open(name, O_RDWR | O_NOCTTY)) < 0) {
        perror("pty");
        return false;
    }
    struct termios t;
    tcgetattr(pty_slave, &t);
    cfmakeraw(&t);
    tcsetattr(pty_slave, TCSANOW, &t);
    nonblock(pty.fd);
    char old[PATH_MAX];
    if (readlink(path, old, sizeof old) >= 0)
        unlink(path); /* only ever replace a symbolic link */
    if (symlink(name, path)) {
        perror(path);
        return false;
    }
    snprintf(pty_link, sizeof pty_link, "%s", path);
    printf("serial port %s -> %s\n", path, name);
    fflush(stdout);
    return true;
}

static void drop_client(void)
{
    if (tcp.fd >= 0) {
        sim_log("tcp   client gone");
        close(tcp.fd);
    }
    tcp.fd = -1;
    tcp.len = 0;
}

static void flush(port_t *p)
{
    while (p->fd >= 0 && p->len) {
        const ssize_t n = write(p->fd, p->out, p->len);
        if (n <= 0) {
            if (n < 0 && errno != EAGAIN && errno != EINTR && p == &tcp)
                drop_client();
            return;
        }
        p->len -= (size_t)n;
        memmove(p->out, p->out + n, p->len);
    }
}

static bool fits(const port_t *p, size_t len, bool solicited)
{
    return p->fd < 0 || p->len + len + (solicited ? 0 : RESERVE) <= OUT_SIZE;
}

/* With nobody connected everything is swallowed, like a serial line. */
bool transport_write(const uint8_t *data, size_t len, bool solicited)
{
    port_t *const ports[] = {&tcp, &pty};
    for (int i = 0; i < 2; i++)
        flush(ports[i]);
    if (!fits(&tcp, len, solicited) || !fits(&pty, len, solicited))
        return false;
    for (int i = 0; i < 2; i++) {
        if (ports[i]->fd >= 0) {
            memcpy(ports[i]->out + ports[i]->len, data, len);
            ports[i]->len += len;
            flush(ports[i]);
        }
    }
    return true;
}

static void read_port(port_t *p, transport_rx_t rx)
{
    uint8_t buf[4096];
    const ssize_t n = read(p->fd, buf, sizeof buf);
    if (n > 0)
        rx(buf, (size_t)n);
    else if (p == &tcp && (n == 0 || (errno != EAGAIN && errno != EINTR)))
        drop_client();
}

void transport_poll(int64_t timeout_us, transport_rx_t rx, transport_event_t connected)
{
    struct pollfd f[3];
    for (int i = 0; i < 3; i++) /* poll skips negative descriptors */
        f[i] = (struct pollfd){.fd = i == 0 ? listener : i == 1 ? tcp.fd : pty.fd,
                               .events = POLLIN};
    if (tcp.len)
        f[1].events |= POLLOUT;
    if (pty.len)
        f[2].events |= POLLOUT;
    const int ms = timeout_us <= 0 ? 0 : (int)((timeout_us + 999) / 1000);
    if (poll(f, 3, ms) <= 0)
        return;
    if (f[1].fd >= 0 && (f[1].revents & (POLLIN | POLLHUP | POLLERR)))
        read_port(&tcp, rx);
    if (f[2].fd >= 0 && (f[2].revents & POLLIN))
        read_port(&pty, rx);
    flush(&tcp);
    flush(&pty);
    if (f[0].fd >= 0 && (f[0].revents & POLLIN)) {
        const int fd = accept(listener, NULL, NULL);
        if (fd >= 0) {
            drop_client();
            const int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            nonblock(fd);
            tcp.fd = fd;
            sim_log("tcp   client connected");
            connected();
        }
    }
}

void transport_close(void)
{
    drop_client();
    if (listener >= 0)
        close(listener);
    if (pty.fd >= 0)
        close(pty.fd);
    if (pty_slave >= 0)
        close(pty_slave);
    if (pty_link[0])
        unlink(pty_link);
}
