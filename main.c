/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Simple "Hello World" HTTP Web Server for Unikraft Unikernel with AWS ENA.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <lwip/netif.h>
#include <lwip/dhcp.h>
#include <lwip/ip_addr.h>

#define SERVER_PORT 80
#define BUFFER_SIZE 1024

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

int main(int argc __attribute__((unused)), char *argv[] __attribute__((unused)))
{
    int server_fd, client_fd;
    struct sockaddr_in server_addr, client_addr;
    socklen_t client_len = sizeof(client_addr);
    char buffer[BUFFER_SIZE];
    int optval = 1;
    struct netif *nf;

    printf("\n=====================================================\n");
    printf(" Unikraft Unikernel Web Server (AWS ENA Native Driver)\n");
    printf(" Target Platform: AWS EC2 (t3.nano)\n");
    printf("=====================================================\n\n");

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

    while (1) {
        client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) {
            continue;
        }

        uint32_t ip = ntohl(client_addr.sin_addr.s_addr);
        printf("[INFO] HTTP request received from %u.%u.%u.%u:%d\n",
               (ip >> 24) & 0xFF, (ip >> 16) & 0xFF, (ip >> 8) & 0xFF, ip & 0xFF,
               ntohs(client_addr.sin_port));

        ssize_t bytes_read = read(client_fd, buffer, sizeof(buffer) - 1);
        if (bytes_read > 0) {
            /* Send HTTP 200 Hello World response */
            ssize_t written = write(client_fd, HTTP_RESPONSE, sizeof(HTTP_RESPONSE) - 1);
            if (written < 0) {
                printf("[ERR] Failed to write response to client\n");
            }
        }

        close(client_fd);
    }

    close(server_fd);
    return 0;
}


