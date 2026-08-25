/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Simple "Hello World" HTTP Web Server for Unikraft Unikernel with AWS ENA.
 *
 * Threading model: the main thread owns the listening socket and accepts
 * connections; every accepted connection is served by a dedicated UK
 * thread.  Blocking read()/write() calls deschedule the calling thread on
 * the socket's UK file poll queue and are woken by the lwIP "tcpip"
 * thread, so no thread busy-waits and many connections can be in flight
 * at once (up to CONFIG_LWIP_NUM_TCPCON).  Exited worker threads are
 * reaped by the cooperative scheduler's idle thread.
 *
 * Worker threads do not call malloc()/free(): the Unikraft heap
 * allocator is not locked, so per-connection request buffers are drawn
 * from a static pool claimed through an atomic bitmap.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <lwip/netif.h>
#include <lwip/dhcp.h>
#include <lwip/ip_addr.h>
#include <uk/sched.h>
#include <uk/thread.h>
#include <uk/atomic.h>

#define SERVER_PORT 80

/* Per-connection request buffer size (fits typical request headers) */
#define BUF_SIZE 8192

/* Static request-buffer pool for worker threads (heap allocator is unlocked) */
#define POOL_SLOTS 512
#define POOL_WORDS ((POOL_SLOTS + 63) / 64)

/* Leaner stacks for worker threads (default is 64 KiB each) */
#define WORKER_STACK    8192
#define WORKER_AUXSTACK 4096

static const char HTTP_RESPONSE[] =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: text/plain; charset=utf-8\r\n"
    "Content-Length: 13\r\n"
    "Connection: close\r\n"
    "Server: Unikraft-ENA/1.0\r\n"
    "\r\n"
    "Hello, World!";

static void netif_status_cb(struct netif *nf)
{
    printf("[INFO] Network Interface %c%c%u updated: IP=%s, link=%d, up=%d\n",
           nf->name[0], nf->name[1], nf->num,
           ip4addr_ntoa(netif_ip4_addr(nf)),
           netif_is_link_up(nf), netif_is_up(nf));
}

/* Pool of request buffers shared by the worker threads */
static char *pool_mem;
static int pool_active;
static unsigned long pool_free_map[POOL_WORDS];

/* Fallback in case the pool allocation at boot fails */
static char fallback_buf[BUF_SIZE];

static void pool_init(void)
{
    int w;
    int slot;

    pool_mem = malloc((size_t)POOL_SLOTS * BUF_SIZE);
    if (pool_mem) {
        pool_active = POOL_SLOTS;
    } else {
        printf("[WARN] Failed to allocate buffer pool; using single shared buffer\n");
        pool_mem = fallback_buf;
        pool_active = 1;
    }

    for (w = 0; w < POOL_WORDS; w++)
        pool_free_map[w] = ~0UL;
    for (slot = pool_active; slot < POOL_SLOTS; slot++)
        pool_free_map[slot / 64] &= ~(1UL << (slot % 64));
}

/* Claim a free pool slot; returns slot index or -1 if exhausted */
static int pool_claim(void)
{
    int w;

    for (w = 0; w < POOL_WORDS; w++) {
        for (;;) {
            unsigned long bits = pool_free_map[w];

            if (!bits)
                break;
            if (uk_and(&pool_free_map[w], ~bits) & bits)
                return w * 64 + __builtin_ctzll(bits);
            /* Slot was taken by another worker; rescan the word */
        }
    }
    return -1;
}

static void pool_release(int slot)
{
    uk_or(&pool_free_map[slot / 64], 1UL << (slot % 64));
}

/* Read until the end of the request headers (\r\n\r\n) is received.
 * Returns 1 on success, 0 if the client closed, -1 on error. */
static int read_request(int fd, char *buf, size_t buflen)
{
    size_t total = 0;

    while (total < buflen) {
        ssize_t n = read(fd, buf + total, buflen - total);

        if (n == 0)
            return 0;
        if (n < 0)
            return -1;

        total += (size_t)n;
        if (strstr(buf, "\r\n\r\n"))
            return 1;
    }
    return 1;
}

/* Send the entire buffer, handling short writes */
static int write_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;

    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);

        if (n <= 0)
            return -1;
        off += (size_t)n;
    }
    return 0;
}

/*
 * Worker thread: handles one client connection end to end.
 * Must end with uk_thread_exit() (uk_thread_fn1_t is __noreturn).
 */
static __attribute__((noreturn)) void conn_handler(void *arg)
{
    int client_fd = (int)(uintptr_t)arg;
    int slot;
    int rc;
    char *buf;

    slot = pool_claim();
    if (slot < 0) {
        printf("[ERR] Worker fd=%d: buffer pool exhausted, closing connection\n",
               client_fd);
        close(client_fd);
        uk_thread_exit();
    }
    buf = pool_mem + (size_t)slot * BUF_SIZE;

    rc = read_request(client_fd, buf, BUF_SIZE);
    if (rc > 0) {
        if (write_all(client_fd, HTTP_RESPONSE, sizeof(HTTP_RESPONSE) - 1) == 0)
            printf("[  OK] Worker fd=%d: request served\n", client_fd);
        else
            printf("[ERR] Worker fd=%d: failed to write response\n", client_fd);
    } else {
        if (rc == 0)
            printf("[INFO] Worker fd=%d: client closed before sending request\n",
                   client_fd);
        else
            printf("[ERR] Worker fd=%d: read error before request received\n",
                   client_fd);
    }

    close(client_fd);
    pool_release(slot);
    uk_thread_exit();
}

int main(int argc __attribute__((unused)), char *argv[] __attribute__((unused)))
{
    int server_fd, client_fd;
    struct sockaddr_in server_addr, client_addr;
    socklen_t client_len = sizeof(client_addr);
    int optval = 1;
    struct netif *nf;
    struct uk_sched *sched;

    printf("\n=====================================================\n");
    printf(" Unikraft Unikernel Web Server (AWS ENA Native Driver)\n");
    printf(" Target Platform: AWS EC2 (t3.nano)\n");
    printf("=====================================================\n\n");

    pool_init();

    printf("[INFO] Inspecting network interfaces...\n");
    for (nf = netif_list; nf != NULL; nf = nf->next) {
        printf("[INFO] Interface %c%c%u: flags=0x%x, up=%d, ip=%s\n",
               nf->name[0], nf->name[1], nf->num, nf->flags,
               netif_is_up(nf),
               ip4addr_ntoa(netif_ip4_addr(nf)));
    }

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        printf("[ERR] Failed to create socket\n");
        return 1;
    }

    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof(optval)) < 0) {
        printf("[WARN] Failed to set SO_REUSEADDR\n");
    }

    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    server_addr.sin_port = htons(SERVER_PORT);

    if (bind(server_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        printf("[ERR] Failed to bind socket to port 80\n");
        close(server_fd);
        return 1;
    }

    if (listen(server_fd, 128) < 0) {
        printf("[ERR] Failed to listen on socket\n");
        close(server_fd);
        return 1;
    }

    printf("[INFO] HTTP server listening on 0.0.0.0:%d\n", SERVER_PORT);
    printf("[INFO] Ready for incoming HTTP requests!\n");
    printf("[INFO] Thread-per-connection: one uk_thread per request\n");

    sched = uk_sched_current();
    if (!sched) {
        printf("[ERR] No current scheduler, cannot create worker threads\n");
        close(server_fd);
        return 1;
    }

    while (1) {
        client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) {
            continue;
        }

        uint32_t ip = ntohl(client_addr.sin_addr.s_addr);
        printf("[INFO] HTTP request received from %u.%u.%u.%u:%d\n",
               (ip >> 24) & 0xFF, (ip >> 16) & 0xFF, (ip >> 8) & 0xFF, ip & 0xFF,
               ntohs(client_addr.sin_port));

        if (uk_sched_thread_create_fn1(sched, conn_handler,
                (void *)(uintptr_t)client_fd,
                WORKER_STACK, WORKER_AUXSTACK,
                false, false, "http-conn", NULL, NULL) == NULL) {
            printf("[ERR] Failed to create worker thread for fd=%d, dropping connection\n",
                   client_fd);
            close(client_fd);
        }
    }

    close(server_fd);
    return 0;
}


