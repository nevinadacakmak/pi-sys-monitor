#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>

#include "metrics.h"

#define PORT              8080
#define BACKLOG           4
#define REFRESH_MS        5000   /* how often metrics are measured */
#define CLIENT_TIMEOUT_S  2      /* longest we wait on one client, send or receive */

static volatile sig_atomic_t keep_running = 1;

static void sig_handler(int sig)
{
    (void)sig;
    keep_running = 0;
}

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* Latest measurement. Requests are answered from here and never trigger a
 * measurement themselves. */
static char cache[4096] = "{}";

static void refresh_cache(void)
{
    char tmp[sizeof(cache)];
    if (calculate_metrics(tmp, sizeof(tmp)) == 0)
        memcpy(cache, tmp, strlen(tmp) + 1);
    else
        syslog(LOG_WARNING, "metrics buffer too small, keeping previous values");
}

/* send() may write less than asked. MSG_NOSIGNAL: if the client has already
 * gone away, return an error instead of killing the daemon with SIGPIPE. */
static int send_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

static void send_response(int fd, int code, const char *reason, const char *body)
{
    char header[256];
    size_t body_len = strlen(body);

    int h = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: application/json; charset=utf-8\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n",
        code, reason, body_len);

    /* never send a cut-off header */
    if (h < 0 || (size_t)h >= sizeof(header))
        return;

    if (send_all(fd, header, (size_t)h) < 0)
        return;
    send_all(fd, body, body_len);
}

/* Client-controlled text must not reach the log with control characters. */
static void sanitize(char *s)
{
    for (; *s; s++)
        if (!isprint((unsigned char)*s))
            *s = '?';
}

static void handle_client(int client_fd)
{
    /* A client that connects and then stays silent (or never reads) must not
     * be able to block the server. */
    struct timeval tv = { CLIENT_TIMEOUT_S, 0 };
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char buffer[8192];
    ssize_t received = recv(client_fd, buffer, sizeof(buffer) - 1, 0);
    if (received <= 0)          /* timeout, reset, or closed without a request */
        return;
    buffer[received] = '\0';

    /* only the request line is looked at: "GET /metrics HTTP/1.1" */
    char method[16] = {0};
    char path[256] = {0};
    if (sscanf(buffer, "%15s %255s", method, path) != 2) {
        send_response(client_fd, 400, "Bad Request", "{\"error\":\"bad request\"}");
        return;
    }
    sanitize(method);
    sanitize(path);

    if (strcmp(path, "/metrics") == 0) {
        syslog(LOG_DEBUG, "%.15s %.100s", method, path);
        send_response(client_fd, 200, "OK", cache);
    } else {
        syslog(LOG_INFO, "404 %.15s %.100s", method, path);
        send_response(client_fd, 404, "Not Found", "{\"error\":\"not found\"}");
    }
}

int main(void)
{
    /* ---- daemonize ---- */
    pid_t pid = fork();
    if (pid < 0)
        return 1;
    if (pid > 0)
        exit(0);                        /* parent */

    if (setsid() < 0)
        return 1;

    int fd = open("/dev/null", O_RDWR);
    if (fd < 0)
        return 1;
    dup2(fd, STDIN_FILENO);
    dup2(fd, STDOUT_FILENO);
    dup2(fd, STDERR_FILENO);
    if (fd > STDERR_FILENO)
        close(fd);

    openlog("pi-sys-monitor", LOG_PID | LOG_CONS, LOG_USER);
    setlogmask(LOG_UPTO(LOG_INFO));     /* LOG_DEBUG here shows every request */

    if (chdir("/") < 0) {
        syslog(LOG_ERR, "chdir failed: %s", strerror(errno));
        return 1;
    }

    /* ---- signals ---- */
    /* No SA_RESTART: with it the kernel silently restarts accept() after the
     * handler runs, and shutdown would wait for the next connection. */
    struct sigaction sa = {0};
    sa.sa_handler = sig_handler;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) < 0 || sigaction(SIGINT, &sa, NULL) < 0) {
        syslog(LOG_ERR, "sigaction failed: %s", strerror(errno));
        return 1;
    }

    /* ---- socket ---- */
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        syslog(LOG_ERR, "socket failed: %s", strerror(errno));
        return 1;
    }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    fcntl(server_fd, F_SETFD, FD_CLOEXEC);  /* docker ps must not inherit our socket */
    fcntl(server_fd, F_SETFL, O_NONBLOCK);  /* accept() after poll() must never block */

    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   /* only Caddy, on this machine */
    address.sin_port = htons(PORT);

    if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        syslog(LOG_ERR, "bind failed: %s", strerror(errno));
        close(server_fd);
        return 1;
    }

    if (listen(server_fd, BACKLOG) < 0) {
        syslog(LOG_ERR, "listen failed: %s", strerror(errno));
        close(server_fd);
        return 1;
    }

    /* first measurement: needs two CPU snapshots, so wait a moment between them */
    metrics_init();
    sleep_ms(500);
    refresh_cache();

    syslog(LOG_INFO, "listening on 127.0.0.1:%d", PORT);

    /* ---- main loop ---- */
    long long next_refresh = now_ms() + REFRESH_MS;

    while (keep_running) {
        long long now = now_ms();
        int wait_ms = next_refresh > now ? (int)(next_refresh - now) : 0;

        struct pollfd pfd = { .fd = server_fd, .events = POLLIN, .revents = 0 };
        int ready = poll(&pfd, 1, wait_ms);     /* returns EINTR on a signal */
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            syslog(LOG_ERR, "poll failed: %s", strerror(errno));
            break;
        }

        if (now_ms() >= next_refresh) {
            refresh_cache();
            next_refresh = now_ms() + REFRESH_MS;
        }

        if (ready > 0 && (pfd.revents & POLLIN)) {
            int client_fd = accept(server_fd, NULL, NULL);
            if (client_fd < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ||
                    errno == ECONNABORTED)
                    continue;
                /* e.g. out of file descriptors: log, back off, keep running */
                syslog(LOG_ERR, "accept failed: %s", strerror(errno));
                sleep_ms(100);
                continue;
            }
            handle_client(client_fd);
            close(client_fd);
        }
    }

    syslog(LOG_INFO, "shutting down");
    close(server_fd);
    closelog();
    return 0;
}
