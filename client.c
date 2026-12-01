/* client.c - simple terminal client for the Hearth & Hand server
 *
 * Build:  gcc -Wall -o client client.c
 * Run:    ./client [server-ip] [port]     (defaults: 127.0.0.1 5000)
 * Type commands (HELP lists them); server replies are printed as they arrive.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>
#include <arpa/inet.h>
#include <sys/socket.h>

int main(int argc, char **argv)
{
    const char *ip = argc > 1 ? argv[1] : "127.0.0.1";
    int port = argc > 2 ? atoi(argv[2]) : 5000;
    struct sockaddr_in addr;
    struct pollfd fds[2];
    char buf[1024];
    int s = socket(AF_INET, SOCK_STREAM, 0);

    if (s < 0) { perror("socket"); return 1; }
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port   = htons((unsigned short)port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) { fprintf(stderr, "bad address\n"); return 1; }
    if (connect(s, (struct sockaddr *)&addr, sizeof addr) < 0) { perror("connect"); return 1; }

    fds[0].fd = 0; fds[0].events = POLLIN;     /* keyboard */
    fds[1].fd = s; fds[1].events = POLLIN;     /* server   */
    for (;;) {
        ssize_t n;
        if (poll(fds, 2, -1) < 0) break;
        if (fds[1].revents & (POLLIN | POLLHUP)) {          /* server -> screen */
            n = recv(s, buf, sizeof buf - 1, 0);
            if (n <= 0) { printf("[connection closed]\n"); break; }
            buf[n] = '\0';
            fputs(buf, stdout);
            fflush(stdout);
        }
        if (fds[0].revents & POLLIN) {                      /* keyboard -> server */
            n = read(0, buf, sizeof buf);
            if (n <= 0) break;
            send(s, buf, (size_t)n, 0);
        }
    }
    close(s);
    return 0;
}
